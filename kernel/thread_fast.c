// Threads that start and end under a share of the kernel lock, for clone_shared
// and exit_shared. The first and the last thread of a process, and all that is
// rare, are left to kernel/process.c.
#include <kernel/clone.h>
#include <kernel/cgroup.h>
#include <kernel/fast.h>
#include <kernel/futex.h>
#include <kernel/ns.h>
#include <kernel/ref.h>
#include <kernel/smp.h>
#include <kernel/tasks.h>
#include <kernel/uring.h>


// The caller has checked the flags. What goes wrong costs a number at most.
enum share thread_start(struct task *p, struct frame *f)
{
    uint64_t *a = f->x, flags = a[0];
    struct space *s = &p->proc->mm->space;
    unsigned tid;
    tasks_enter();
    unsigned slot = task_reserve(&tid);
    tasks_leave();
    if (!slot)
        return SHARE_LEAVE;
    uintptr_t stack = slot_ready(slot) ? alloc_pages(TASK_PAGES) : 0;
    space_lock(s);
    bool ok = stack && (!(flags & CLONE_PARENT_SETTID) || user_fast(s, a[2], &tid, sizeof tid, true)) &&
              (!(flags & CLONE_CHILD_SETTID) || user_fast(s, a[4], &tid, sizeof tid, true));
    space_unlock(s);
    if (!ok) {
        if (stack)
            free_pages(stack, TASK_PAGES);
        tasks_enter();
        task_unreserve(slot);
        tasks_leave();
        return SHARE_LEAVE;
    }
    struct task *t = slot_task(slot);
    thread_prepare(t, slot, p, f, stack);
    t->tid = tid;
    t->saved->psr &= ~SINGLE_STEP;
    t->saved->x[0] = 0;
    t->saved->usp = a[1];
    if (flags & CLONE_SETTLS)
        t->saved->tls = a[3];
    if (flags & CLONE_CHILD_CLEARTID)
        t->clear_tid = a[4];
    a[0] = tid;
    tasks_enter();
    thread_publish(t);
    tasks_leave();
    cpu_offer(t);
    return SHARE_DONE;
}

// One sleeper on the word at clear_tid can go on right here.
static struct task *join(struct cpu *c, struct task *sleepers)
{
    struct task *w = sleepers;
    if (!w)
        return NULL;
    w->queue = NULL;
    w->wait_next = NULL;
    w->wake = 0;
    w->wall = false;
    return rouse(c, w, true) ? w : NULL;
}

// The space stays while refs counts this thread, which the lock decides. After
// that nothing of the process or the task may be touched.
enum share thread_end(struct task *t)
{
    struct process *p = t->proc;
    struct space *s = &p->mm->space;
    struct cpu *c = this_cpu();
    struct futex_key k;
    struct bucket *b = NULL;
    struct task *sleepers = NULL;
    unsigned zero = 0;
    if (t == p->head || uring_rings || t->entered || tasks_traced || t->vfork_wait || p->lingering ||
        t->ns != &init_nsset || t->user != &init_userns)
        return SHARE_LEAVE;
    space_lock(s);
    bool ok =
        robust_empty(t, s) && (!t->clear_tid || (!(t->clear_tid & 3) && futex_key_fast(s, t->clear_tid, false, &k)));
    if (ok) {
        tasks_enter();
        // The word is the last thing that can fail, and the first that others see.
        ok = p->refs > 1 && (!t->clear_tid || user_fast(s, t->clear_tid, &zero, sizeof zero, true));
        if (!ok)
            tasks_leave();
    }
    if (!ok) {
        space_unlock(s);
        return SHARE_LEAVE;
    }
    if (t->clear_tid) {
        long n;
        b = futex_bucket(k);
        spin_lock(&b->lock, RANK_WAIT);
        sleepers = futex_collect(b, k, 1, ~0u, &n);
        spin_unlock(&b->lock);
    }
    uintptr_t stack = t->stack;
    share_charge(c, t);
    ns_exit(t);
    trace_release(t);
    t->robust = t->clear_tid = 0;
    t->stack = 0;
    t->saved = NULL;
    t->cpu = NULL;
    t->state = ZOMBIE;
    cgroup_count(p, -1);
    __atomic_store_n(&p->refs, p->refs - 1, __ATOMIC_RELEASE);
    space_unlock(s);
    task_slot(t->slot, NULL);
    struct task *next = join(c, sleepers);
    tasks_leave();
    free_pages(stack, TASK_PAGES); // this is the stack of the CPU
    return share_switch(next, false);
}
