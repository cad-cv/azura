// The end of a process with one thread and wait4 under a share of the kernel
// lock. exit_shared and wait_shared leave everything rare to kernel/process.c
// and kernel/wait.c.
#include <kernel/sysno.h>
#include <kernel/anonfd.h>
#include <kernel/cgroup.h>
#include <kernel/disk.h>
#include <kernel/fast.h>
#include <kernel/ipc.h>
#include <kernel/mount.h>
#include <kernel/ref.h>
#include <kernel/swap.h>
#include <kernel/tasks.h>
#include <kernel/timer.h>
#include <kernel/uffd.h>
#include <kernel/uring.h>
#include <kernel/vfs.h>


// While this CPU has its share, only sharers and calls of kernel/alone.c change
// anything. So the parent stays, and of what matters here it can only change
// its mask. A handler, or a parent that ignores its children, needs more.
static bool parent_fits(struct task *t)
{
    struct task *p = t->proc->parent;
    if (!p || !p->proc->refs || p->waitset || (t->proc->exit_signal && t->proc->exit_signal != SIGCHLD))
        return false;
    if (p->proc->refs != 1)
        TASK_EACH(i) { // sigtimedwait needs the kernel lock, so nobody begins it now
            struct task *w = processes[i];
            if (w && w->waitset && w->proc == p->proc)
                return false;
        }
    const struct signal_action *a = &p->proc->actions[SIGCHLD];
    return !t->proc->exit_signal || (!a->handler && !(a->flags & 2));
}

bool robust_empty(struct task *t, struct space *s)
{
    uintptr_t head[3];
    return !t->robust || (user_fast(s, t->robust, head, sizeof head, false) && head[0] == t->robust && !head[2]);
}

// Nobody else can see the word at clear_tid.
static bool futexes_fit(struct task *t, struct space *s)
{
    if (!robust_empty(t, s))
        return false;
    if (!t->clear_tid)
        return true;
    struct region *r = t->proc->mm->users == 1 ? region_find(s->root, t->clear_tid) : NULL;
    return r && !(r->flags & R_SHARED);
}

// The last owner of a file leaves it to share_later, which has room for 128 in
// one call. A file with 16 owners takes 16 regions to be left alone.
static bool memory_fits(struct space *s)
{
    unsigned files = 0, few = 0;
    if (uffd_used || swap_active)
        return false;
    for (struct region *r = *regions_of(s->root); r; r = r->next) {
        if (r->name || (r->file && r->file->node->sb->kind == SHMFS))
            return false;
        if (r->file) {
            files++;
            few += __atomic_load_n(&r->file->refs, __ATOMIC_RELAXED) < 16;
        }
    }
    return files <= 480 && few <= 24;
}

// Descriptions that others share. Closing the last one can do anything.
static bool files_fit(struct process *p)
{
    if (p->capacity != INLINE_FDS)
        return false;
    for (unsigned i = 0; i < p->capacity; i++) {
        struct file *f = p->files[i];
        if (f && (f->socket || __atomic_load_n(&f->refs, __ATOMIC_RELAXED) == 1))
            return false;
    }
    return !locks_owned(p->pid);
}

// False if another owner has gone meanwhile. The parent must find that file
// closed when it hears of the end, so the ordinary path takes over with those
// that are left. Nobody sees the descriptors of a process with one thread.
static bool files_drop(struct process *p)
{
    for (unsigned i = 0; i < p->capacity; i++) {
        struct file *f = p->files[i];
        if (f && ref_drop(&f->refs))
            return false; // and still an owner
        p->files[i] = NULL;
    }
    return true;
}

static void names_drop(struct process *p)
{
    fs_exit(p);
    release(p->exe);
    mnt_put(p->exemnt);
    p->exe = NULL;
    p->exemnt = NULL;
}

bool rouse(struct cpu *c, struct task *w, bool here)
{
    if (here && share_fit(c, w)) {
        w->state = RUNNING;
        return true;
    }
    __atomic_store_n(&w->state, READY, __ATOMIC_RELEASE);
    task_look(w);
    cpu_offer(w);
    return false;
}

// Under tasks_lock. One thread at most goes on here, if here allows it.
static struct task *tell_parent(struct cpu *c, struct task *t, bool here)
{
    struct task *p = t->proc->parent, *next = NULL;
    bool blocked = false;
    TASK_EACH(i) {
        struct task *w = p->proc->refs == 1 && p->saved ? p : processes[i];
        if (w && w->proc == p->proc && w->saved) {
            blocked |= __atomic_load_n(&w->sigmask, __ATOMIC_RELAXED) & BIT_SIG(SIGCHLD);
            if (w->sleeping == CHILD && w->state == WAITING && rouse(c, w, here && !next))
                next = w;
        }
        if (w == p && p->proc->refs == 1 && p->saved)
            break;
    }
    // A parent that blocked the signal and then found the child alive had this
    // lock before us, so its mask is up to date here.
    if (blocked && t->proc->exit_signal)
        signal_note(
            p, (struct siginfo){.signo = SIGCHLD, .code = 1, .pid = t->proc->pid, .uid = t->uid, .status = t->status});
    return next;
}

// exit and exit_group. All that is private goes first, then the lock is held
// for as long as it takes to become a zombie and to tell the parent.
enum share exit_shared(struct task *t, struct frame *f)
{
    struct process *p = t->proc;
    struct image *mm = p->mm;
    struct space *s = &mm->space;
    if (p->refs != 1 && f->x[8] == SYS_exit)
        return thread_end(t);
    if (p->refs != 1 || t != p->head || p->pid == 1 || pid_init(p) || p->children || p->leader || p->watch ||
        p->timers || p->cgroup != &root_cgroup || p->lingering || tasks_stopped || tasks_traced || uring_rings ||
        t->entered || sem_undoing() || signalfd_any() || t->user != &init_userns || t->ns != &init_nsset ||
        pidns_of(t) != &init_pidns || !processes[0]->proc->refs || !parent_fits(t) || !files_fit(p))
        return SHARE_LEAVE;
    space_lock(s);
    bool fits = futexes_fit(t, s) && (mm->users > 1 || memory_fits(s));
    space_unlock(s);
    if (!fits || !files_drop(p))
        return SHARE_LEAVE;

    struct cpu *c = this_cpu();
    int status = f->x[0] & 255;
    uintptr_t stack = t->stack;
    names_drop(p);
    leave_image(t);
    ns_exit(t);
    p->ctty = NULL;
    share_charge(c, t);

    tasks_enter();
    struct task *lender = p->lender, *next = NULL;
    if (lender) {
        lender->trace.released = p->pid;
        lender->vfork_wait = false;
        p->lender = NULL;
        if (rouse(c, lender, true))
            next = lender;
    }
    cgroup_leave(p);
    t->status = status;
    t->stack = 0;
    t->saved = NULL;
    t->cpu = NULL;
    t->state = ZOMBIE;
    p->refs = 0;
    struct task *waiter = tell_parent(c, t, !next);
    tasks_leave();
    free_pages(stack, TASK_PAGES); // this is the stack of the CPU
    return share_switch(waiter ? waiter : next, false);
}

// The caller sleeps until one of its children ends. From the moment the lock is
// free the child may wake it and another CPU run it.
static enum share block(struct task *p, struct frame *f)
{
    struct cpu *c = this_cpu();
    f->pc -= CALL_SIZE;
    p->trace.x0 = f->x[0];
    p->bad_buffer = false;
    p->saved = f;
    p->sleeping = CHILD;
    share_charge(c, p);
    p->cpu = NULL;
    p->state = WAITING;
    tasks_leave();
    return share_switch(NULL, false);
}

static bool usage(struct space *s, uintptr_t out, const struct process *p)
{
    uint64_t u = p->user_ns, k = p->system_ns;
    long all[18] = {u / 1000000000, u / 1000 % 1000000, k / 1000000000, k / 1000 % 1000000};
    return user_fast(s, out, all, sizeof all, true);
}

#define NOHANG 1
#define STOPPED 2 // nobody is, or the call goes the long way
// wait4 for children that end.
enum share wait_shared(struct task *p, struct frame *f)
{
    uint64_t *a = f->x;
    struct space *s = &p->proc->mm->space;
    int pid = a[0];
    unsigned options = a[2], group = pid ? 0u - (unsigned)pid : p->proc->pgid;
    if ((options & ~(NOHANG | STOPPED)) || pid == INT32_MIN || pidns_of(p) != &init_pidns || tasks_traced ||
        tasks_stopped)
        return SHARE_LEAVE;
    bool found = false, odd = false;
    space_lock(s);
    tasks_enter();
    struct task **link = &p->proc->head->proc->children, *t;
    for (; (t = *link); link = &t->proc->sibling) {
        struct process *q = t->proc;
        if (q->exit_signal != SIGCHLD || (pid > 0 ? t->tid != (unsigned)pid : pid != -1 && q->pgid != group))
            continue;
        found = true;
        odd = q->lingering || q->watch;
        if (!q->refs || odd)
            break;
    }
    if (!t && found && !(options & NOHANG)) {
        space_unlock(s);
        return block(p, f);
    }
    long result = found ? 0 : -ECHILD;
    if (t) {
        int status = wait_status(t);
        result = t->tid;
        if (!odd && (!a[1] || user_fast(s, a[1], &status, sizeof status, true)) && (!a[3] || usage(s, a[3], t->proc))) {
            p->proc->children_user += t->proc->user_ns + t->proc->children_user;
            p->proc->children_system += t->proc->system_ns + t->proc->children_system;
            task_unlink(link);
        } else
            odd = true;
    }
    tasks_leave();
    space_unlock(s);
    if (odd)
        return SHARE_LEAVE;
    p->sleeping = NONE;
    a[0] = result;
    return SHARE_DONE;
}
