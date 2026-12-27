// Process table and child lists.
#include <kernel/clone.h>
#include <kernel/sysno.h>
#include <kernel/signal.h>
#include <kernel/tty.h>
#include <kernel/boot.h>
#include <kernel/smp.h>
#include <kernel/ipc.h>
#include <kernel/timer.h>
#include <kernel/uring.h>
#include <kernel/cgroup.h>
#include <kernel/tasks.h>

struct task *processes[MAX_TASKS];
uint64_t task_map[MAX_TASKS / 64], look_map[MAX_TASKS / 64], timed_map[MAX_TASKS / 64];
unsigned task_end = 64; // lower once a task has left, tests fill the first slots by hand
unsigned task_limit = MAX_TASKS;
struct spin tasks_lock;
bool tasks_stopped, tasks_traced;

// Sharers call this under tasks_lock. Others of them search without it: they
// find the bit first, then the slot, then a state, and memory of tasks stays.
void task_slot(unsigned slot, struct task *t)
{
    uint64_t bit = 1UL << (slot % 64), *word = &task_map[slot / 64];
    __atomic_store_n(&processes[slot], t, __ATOMIC_RELEASE);
    *word = t ? *word | bit : *word & ~bit;
    if (t) {
        if (slot >= task_end)
            __atomic_store_n(&task_end, slot + 1, __ATOMIC_RELEASE);
        __atomic_fetch_or(&look_map[slot / 64], bit, __ATOMIC_SEQ_CST);
        return;
    }
    __atomic_fetch_and(&look_map[slot / 64], ~bit, __ATOMIC_SEQ_CST);
    if (timed_map[slot / 64] & bit)
        __atomic_fetch_and(&timed_map[slot / 64], ~bit, __ATOMIC_RELAXED);
    unsigned end = task_end;
    while (end && !processes[end - 1])
        end--;
    if (end != task_end)
        __atomic_store_n(&task_end, end, __ATOMIC_RELEASE);
}

// The first slot of look_map in this range, or its end.
unsigned look_next(unsigned from, unsigned to)
{
    for (unsigned word = from / 64; from < to; from = ++word * 64) {
        uint64_t bits = __atomic_load_n(&look_map[word], __ATOMIC_ACQUIRE) >> from % 64;
        if (bits) {
            from += __builtin_ctzl(bits);
            return from < to ? from : to;
        }
    }
    return to;
}

void task_look_all(void)
{
    for (unsigned word = 0; word * 64 < task_end; word++)
        __atomic_fetch_or(&look_map[word], task_map[word], __ATOMIC_SEQ_CST);
}

// Something changed for every thread of a process.
void task_look_group(struct process *p)
{
    if (p->refs == 1 && p->head->saved && p->head->proc == p) {
        task_look(p->head);
        return;
    }
    TASK_EACH(i)
        if (processes[i] && processes[i]->proc == p)
            task_look(processes[i]);
}
// What a slot needs, made for its first task and kept for all later ones.
struct place {
    struct process process;
    struct task task;
    struct siginfo info;
};
#define PLACE_PAGES ((sizeof(struct place) + PAGE_SIZE - 1) / PAGE_SIZE)
#define INBOX_PAGES (TASK_PAGES - STACK_PAGES)
static struct place *places[MAX_TASKS];
static unsigned next_pid, highest; // the highest number that clone3 asked for
unsigned created_tasks;
static uintptr_t retired_stack;

static struct place *place(unsigned slot)
{
    if (!places[slot]) {
        uintptr_t pa = alloc_pages(PLACE_PAGES + INBOX_PAGES);
        if (!pa)
            return NULL;
        places[slot] = direct(pa);
        memset(places[slot], 0, PLACE_PAGES * PAGE_SIZE);
    }
    return places[slot];
}

bool slot_ready(unsigned slot)
{
    return place(slot);
}

struct task *slot_task(unsigned slot)
{
    return &places[slot]->task;
}

struct process *slot_process(unsigned slot)
{
    return &places[slot]->process;
}

struct siginfo *slot_info(unsigned slot)
{
    return &places[slot]->info;
}

void *slot_inbox(unsigned slot)
{
    return (char *)place(slot) + PLACE_PAGES * PAGE_SIZE;
}

// Few tasks are the usual case, so the first places are there from the start.
#define FIRST_PLACES 128
void places_prepare(void)
{
    for (unsigned i = 0; i < FIRST_PLACES; i++)
        if (!place(i))
            panic("no memory for tasks");
}

// After the last task.
void places_free(void)
{
    for (unsigned i = FIRST_PLACES; i < MAX_TASKS; i++)
        if (places[i]) {
            free_pages(physical(places[i]), PLACE_PAGES + INBOX_PAGES);
            places[i] = NULL;
        }
}

// The lowest free slot but the first, which is that of PID 1.
static unsigned slot_free(void)
{
    for (unsigned word = 0; word * 64 < task_limit; word++) {
        uint64_t vacant = ~task_map[word] & (word ? ~0UL : ~1UL);
        if (vacant) {
            unsigned slot = word * 64 + __builtin_ctzl(vacant);
            return slot < task_limit ? slot : 0;
        }
    }
    return 0;
}

unsigned task_reserve(unsigned *tid)
{
    unsigned slot = next_pid > highest && next_pid <= INT32_MAX ? slot_free() : 0;
    if (slot) {
        task_map[slot / 64] |= 1UL << slot % 64;
        *tid = next_pid++;
    }
    return slot;
}

void task_unreserve(unsigned slot)
{
    task_map[slot / 64] &= ~(1UL << slot % 64);
}

// Called after switching away from the exiting task's EL1 stack.
void collect_stack(void)
{
    if (retired_stack)
        free_pages(retired_stack, TASK_PAGES);
    retired_stack = 0;
}

static void link_child(struct task *parent, struct task *t)
{
    t->proc->parent = parent;
    t->proc->ppid = parent->proc->pid;
    t->proc->sibling = parent->proc->children;
    parent->proc->children = t;
}

bool task_prepare(struct task *t, unsigned slot, struct task *parent)
{
    struct place *own = place(slot);
    if (!own)
        return false;
    struct process *p = t->proc = &own->process;
    if (t != &own->task) {
        if (!(p->mm = new_image(t->image)))
            return false;
        t->image = (struct image){0};
        p->exe = t->exe;
    }
    t->stack = alloc_pages(TASK_PAGES);
    if (!t->stack)
        return false;
    t->saved = direct(t->stack + STACK_PAGES * PAGE_SIZE - sizeof(struct frame));
    cred_start(t, parent);
    p->undumpable = parent && parent->proc->undumpable;
    p->refs = 1;
    p->system_ns = p->user_ns = p->children_system = p->children_user = 0;
    p->head = t;
    limits_start(p, parent ? parent->proc : NULL);
    t->state = WAITING; // no sharer may run it before task_publish
    t->slot = slot;
    t->pinned = parent && parent->pinned;
    if (t->pinned)
        t->affinity = parent->affinity;
    t->cpu = NULL;
    sched_inherit(t, parent);
    t->started = monotonic_ns() / 10000000;
    t->system_ns = t->user_ns = 0;
    memset(t->comm, 0, sizeof t->comm);
    if (parent)
        memcpy(t->comm, parent->comm, sizeof t->comm);
    else if (p->exe)
        memcpy(t->comm, p->exe->name, sizeof t->comm - 1);
    p->pgid = parent ? parent->proc->pgid : 0;
    p->sid = parent ? parent->proc->sid : 0;
    p->ctty = parent ? parent->proc->ctty : NULL;
    p->leader = p->execed = p->reported = false;
    p->stopped = 0;
    signal_init(t, parent);
    p->ppid = 0;
    p->parent = p->children = p->sibling = NULL;
    p->lender = NULL;
    p->lingering = p->personality = 0;
    p->death_signal = 0;
    p->subreaper = false;
    p->oom_adjust = parent ? parent->proc->oom_adjust : 0;
    p->watch = NULL;
    p->exit_signal = SIGCHLD;
    trace_start(t, parent);
    t->vfork_wait = t->bad_buffer = t->bad_fd = false;
    if (!files_init(t, parent)) {
        trace_release(t);
        free_pages(t->stack, TASK_PAGES);
        t->stack = 0;
        ns_exit(t);
        return false;
    }
    p->pidns = (struct pidns *)ns_get(t->ns->of[NS_PID]);
    t->robust = t->cold = 0;
    t->populate = (struct range){0};
    t->clear_tid = t->sigmask = t->wake = 0;
    t->progress = 0;
    t->batch = 0;
    t->deadline = 0;
    t->queue = NULL;
    t->links = NULL;
    t->ticks = t->status = 0;
    return true;
}

void task_publish(struct task *t, unsigned slot, struct task *parent, enum task_state state)
{
    if (parent)
        link_child(parent->proc->head, t);
    t->proc->serial = created_tasks++;
    cgroup_join(t, parent ? cgroup_of(parent) : &root_cgroup);
    task_slot(slot, t);
    __atomic_store_n(&t->state, state, __ATOMIC_RELEASE);
}

bool task_start(struct task *t, unsigned slot, struct task *parent)
{
    if (!task_prepare(t, slot, parent))
        return false;
    if (!slot)
        next_pid = 1;
    t->tid = t->proc->pid = next_pid++;
    task_publish(t, slot, parent, READY);
    if (!parent) {
        // PID 1 has opened console stdio. Establish its session before EL0.
        session_call(t, SYS_setsid, 0, 0);
        tty_control(t, &console_tty, 0x540e, 0);
    }
    return true;
}

#define TID_FLAGS                                                                                                \
    (CLONE_PTRACE | CLONE_SYSVSEM | CLONE_SETTLS | CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID | CLONE_UNTRACED | \
     CLONE_CHILD_SETTID)

bool tid_used(unsigned tid)
{
    TASK_EACH(i)
        if (processes[i] && (processes[i]->tid == tid || processes[i]->proc->pid == tid ||
                             processes[i]->proc->pgid == tid || processes[i]->proc->sid == tid))
            return true;
    return false;
}

// The slot had other tasks before, and sharers may still look at its state and
// go to its process. So proc is never NULL, and only thread_publish makes the
// state READY.
void thread_prepare(struct task *t, unsigned slot, struct task *p, const struct frame *f, uintptr_t stack)
{
    size_t after = offsetof(struct task, proc) + sizeof t->proc,
           behind = offsetof(struct task, state) + sizeof t->state;
    __atomic_store_n(&t->state, WAITING, __ATOMIC_RELAXED);
    __atomic_store_n(&t->proc, p->proc, __ATOMIC_RELAXED);
    memset(t, 0, offsetof(struct task, proc));
    memset((char *)t + after, 0, offsetof(struct task, state) - after);
    memset((char *)t + behind, 0, sizeof *t - behind);
    t->stack = stack;
    t->saved = direct(t->stack + STACK_PAGES * PAGE_SIZE - sizeof(struct frame));
    frame_copy(t->saved, f);
    t->sigmask = p->sigmask;
    t->pinned = p->pinned;
    t->affinity = p->affinity;
    sched_inherit(t, p);
    t->slot = slot;
    t->started = monotonic_ns() / 10000000;
    memcpy(t->comm, p->comm, sizeof t->comm);
    cred_start(t, p);
    signal_init(t, p);
    trace_start(t, p);
}

void thread_publish(struct task *t)
{
    __atomic_store_n(&t->proc->refs, t->proc->refs + 1, __ATOMIC_RELAXED);
    created_tasks++;
    cgroup_count(t->proc, 1);
    task_slot(t->slot, t);
    __atomic_store_n(&t->state, READY, __ATOMIC_RELEASE);
}

static long start_process(struct task *p, struct task *t, unsigned slot, struct clone *c, unsigned own)
{
    t->proc = &places[slot]->process;
    if (c->flags & CLONE_VM) {
        t->proc->mm = p->proc->mm;
        t->proc->mm->users++;
    } else {
        if (!(t->proc->mm = new_image(*p->proc->mm)))
            return -ENOMEM;
        t->proc->mm->space.root = 0;
        t->proc->mm->lock_future = 0;
        t->proc->mm->mdwe = mdwe_inherit(p->proc->mm);
        if (!space_copy(&t->proc->mm->space, &p->proc->mm->space)) {
            lose_image(t->proc->mm);
            return -ENOMEM;
        }
    }
    if ((c->flags & CLONE_CHILD_SETTID) &&
        copy_to_user(&t->proc->mm->space, c->child_tid, &own, sizeof own)) {
        int err = t->proc->mm->space.oom ? -ENOMEM : -EFAULT;
        drop_image(t);
        return err;
    }
    if (!task_start(t, slot, p)) {
        drop_image(t);
        return -ENOMEM;
    }
    if (c->flags & CLONE_FS)
        fs_share(t->proc, p->proc);
    frame_copy(t->saved, p->saved);
    t->sigmask = p->sigmask;
    t->proc->exit_signal = c->signal;
    t->proc->personality = p->proc->personality;
    if ((c->flags & CLONE_PARENT) && p->proc->parent) {
        // A sibling takes over the caller's parent and exit signal.
        p->proc->head->proc->children = t->proc->sibling;
        t->proc->exit_signal = p->proc->exit_signal;
        link_child(p->proc->parent, t);
    }
    if (c->flags & CLONE_CLEAR_SIGHAND)
        for (int i = 1; i <= 64; i++)
            if (t->proc->actions[i].handler != 1)
                t->proc->actions[i] = (struct signal_action){0};
    return 0;
}

long clone_task(struct task *p, struct clone *c)
{
    uint64_t flags = c->flags;
    bool thread = flags & CLONE_THREAD, share = !thread && (flags & CLONE_VM);
    uint64_t known = TID_FLAGS | (thread ? CLONE_THREAD_SHARED
                                         : CLONE_PIDFD | CLONE_PARENT | CLONE_VFORK | CLONE_VM | CLONE_FS |
                                               CLONE_CLEAR_SIGHAND | CLONE_INTO_CGROUP | NS_FLAGS);
    if (!thread && (flags & CLONE_FS) && (flags & (CLONE_NEWNS | CLONE_NEWUSER)))
        return -EINVAL; // who shares root and directory sees the same mounts
    if ((flags & ~known) || c->signal > 64 ||
        (thread && ((flags & CLONE_THREAD_SHARED) != CLONE_THREAD_SHARED || !c->stack || c->signal)) ||
        (share && !(flags & CLONE_VFORK)) || ((flags & CLONE_PARENT) && pid_init(p->proc))) {
        print("[clone] unsupported flags=");
        hex(flags | c->signal);
        print("\n");
        return -EINVAL;
    }
    if (c->stack >= USER_TOP || (c->stack & (STACK_ALIGN - 1)))
        return -EINVAL;
    if (limit_processes(p))
        return -EAGAIN;
    if (thread && p->ns->of[NS_PID] != &pidns_of(p)->ns)
        return -EINVAL; // unshare(CLONE_NEWPID) is for processes
    int err = 0;
    struct cgroup *group = flags & CLONE_INTO_CGROUP ? cgroup_fd(p, c->cgroup, &err) : cgroup_of(p);
    if (err || (err = cgroup_admit(p, group)))
        return err;
    unsigned i = slot_free();
    while (!c->tid && next_pid <= INT32_MAX && next_pid <= highest && tid_used(next_pid))
        next_pid++; // clone3 may have placed a task ahead of the counter
    if (!i || !place(i) || (!c->tid && next_pid > INT32_MAX))
        return -EAGAIN;
    if (c->tid && tid_used(c->tid))
        return -EEXIST;
    bool chosen = c->tid;
    if (!chosen)
        c->tid = next_pid;
    else if (c->tid > highest)
        highest = c->tid;
    struct task *t = &places[i]->task;
    struct space *s = &p->proc->mm->space;
    struct userns *user = NULL;
    struct nsset *set = NULL;
    if ((flags & NS_FLAGS) && (err = ns_prepare(p, flags, &user, &set)))
        return err;
    struct pidns *pids = thread ? pidns_of(p) : (struct pidns *)(set ? set : p->ns)->of[NS_PID];
    if ((err = pid_assign(pids, c->tid, c->set_tid, c->set_count))) {
        if (set)
            ns_cancel(user, set);
        return err;
    }
    unsigned shown = pid_out(p, c->tid), own = pid_local(pids, c->tid);
    if ((flags & CLONE_PARENT_SETTID) && copy_to_user(s, c->parent_tid, &shown, sizeof shown)) {
        if (set)
            ns_cancel(user, set);
        return -EFAULT;
    }
    if (thread) {
        uintptr_t stack = alloc_pages(TASK_PAGES);
        if (!stack)
            return -EAGAIN;
        thread_prepare(t, i, p, p->saved, stack);
        thread_publish(t);
        task_ready(t);
        if (flags & CLONE_CHILD_SETTID)
            copy_to_user(s, c->child_tid, &own, sizeof own);
    } else {
        int fd = -1;
        if (flags & CLONE_PIDFD) { // reserve it first, nothing below can fail after the child exists
            fd = pidfd_create(p, NULL, 0);
            err = fd < 0 ? fd : copy_to_user(s, c->pidfd, &fd, sizeof fd) ? -EFAULT : 0;
        }
        if (!err)
            err = start_process(p, t, i, c, own);
        if (err) {
            if (fd >= 0)
                close_fd(p, fd);
            if (set)
                ns_cancel(user, set);
            return err;
        }
        if (set) {
            ns_commit(t, flags, user, set);
            ns_put(&t->proc->pidns->ns);
            t->proc->pidns = (struct pidns *)ns_get(&pids->ns);
        }
        if (pids->level && !pids->init)
            pids->init = t->proc;
        if (group != cgroup_of(p)) {
            cgroup_leave(t->proc);
            cgroup_join(t, group);
        }
        if (fd >= 0) {
            // The child must not inherit its own descriptor.
            close_fd(t, fd);
            pidfd_bind(getfile(p, fd), t->proc, c->tid);
        }
        t->proc->pid = c->tid;
    }
    t->tid = c->tid;
    if (thread)
        next_pid += !chosen;
    else if (chosen)
        next_pid--; // task_start took one
    t->saved->x[0] = 0;
    if (c->stack)
        t->saved->usp = c->stack;
    if (flags & CLONE_SETTLS)
        t->saved->tls = c->tls;
    if (flags & CLONE_CHILD_CLEARTID)
        t->clear_tid = c->child_tid;
    if (flags & CLONE_VFORK) {
        t->proc->lender = p;
        p->vfork_wait = true;
        p->state = WAITING;
    }
    trace_created(p, t, flags, c->signal);
    return shown;
}

void task_unlink(struct task **link)
{
    struct task *child = *link;
    *link = child->proc->sibling;
    task_slot(child->slot, NULL);
    child->proc->parent = child->proc->sibling = NULL;
    struct pidns *pids = child->proc->pidns;
    child->proc->pidns = NULL;
    ns_put(&pids->ns);
    pidfd_reaped(child->proc);
}

// Nothing holds an exited process back except threads or a foreign tracer.
static bool reapable(struct task *t)
{
    return !t->proc->refs && !t->proc->lingering && !t->trace.tracer;
}

// Free a zombie's slot. The last collected thread releases its leader.
void task_reap(struct task *t)
{
    struct process *proc = t->proc;
    if (t != proc->head) {
        task_slot(t->slot, NULL);
        if (!--proc->lingering && !proc->refs)
            exit_notify(proc->head);
        return;
    }
    struct task **link = &proc->parent->proc->children;
    while (*link != t)
        link = &(*link)->proc->sibling;
    task_unlink(link);
}

// Announce a finished process to its tracer, then to its parent.
void exit_notify(struct task *t)
{
    struct task *p = t->proc->parent;
    int code = t->status >= 0                                           ? 1
               : signal_core(-t->status) && rlimit(t->proc, LIMIT_CORE) ? 3
                                                                        : 2,
        status = t->status < 0 ? -t->status : t->status;
    if (t->proc->lingering)
        return;
    pidfd_edge(t->proc, POLL_IN);
    if (t->trace.tracer && t->trace.tracer != p) {
        trace_notify(t, code, status);
        return;
    }
    // Once its first process is gone nobody inside a namespace waits any more.
    struct pidns *ns = t->proc->pidns;
    if (ns && ns->dead && ns->init != t->proc && (p == processes[0] || pid_visible(ns, p))) {
        task_reap(t);
        return;
    }
    signal_child(t, code, status);
    if (!p->proc->refs || (t->proc->exit_signal == SIGCHLD &&
        (p->proc->actions[17].handler == 1 || (p->proc->actions[17].flags & 2))))
        task_reap(t);
}

static void bury(struct task *t)
{
    evict(t); // its saved frame and stack are ours from here
    // A sibling may exec or exit_group while this thread is in vfork.
    if (t->vfork_wait)
        for (struct task *c = t->proc->children; c; c = c->proc->sibling)
            if (c->proc->lender == t)
                c->proc->lender = NULL;
    cancel_wait(t);
    uring_exit(t);
    uring_leave(t);
    futex_exit(t);
    uintptr_t sp = stack_pointer();
    if (sp - (uintptr_t)direct(t->stack) < STACK_PAGES * PAGE_SIZE)
        retired_stack = t->stack;
    else
        free_pages(t->stack, TASK_PAGES);
    t->stack = 0;
    t->saved = NULL;
    t->state = ZOMBIE;
    t->proc->refs--;
    trace_release(t);
    ns_exit(t);
    cgroup_count(t->proc, -1);
    if (t == t->proc->head)
        return;
    if (t->trace.tracer) { // zombie until the tracer waits for this thread
        t->proc->lingering++;
        trace_notify(t, 1, t->status);
    } else
        task_slot(t->slot, NULL);
}

void retire_peers(struct task *t)
{
    for (unsigned i = 0; i < task_end && t->proc->refs > 1; i++) {
        struct task *p = processes[i];
        if (p && p != t && p->proc == t->proc && p->saved) {
            p->status = t->status;
            bury(p);
        }
    }
}

void thread_exit(struct task *t, int status)
{
    if (t->proc->refs == 1) {
        task_exit(t, t->proc->head == t ? status : t->proc->head->status);
        return;
    }
    t->status = status;
    uring_inherit(t);
    bury(t);
}

void reap_zombies(void)
{
    for (unsigned i = 0; i < task_end; i++) {
        struct task *t = processes[i];
        if (!t || !t->proc->refs || t != t->proc->head)
            continue;
        struct task **link = &t->proc->children;
        while (*link)
            if (reapable(*link))
                task_unlink(link);
            else
                link = &(*link)->proc->sibling;
    }
}

// Who adopts the children of a process: the nearest ancestor that asked for
// it, the first process of the PID namespace, or PID 1.
static struct task *reaper(struct task *t)
{
    struct pidns *ns = pidns_of(t);
    if (ns->dead)
        return processes[0];
    for (struct task *p = t->proc->parent; p && p != processes[0]; p = p->proc->parent)
        if (p->proc->subreaper && p->proc->refs && pidns_of(p) == ns)
            return p;
    return ns->level && ns->init && ns->init->refs ? ns->init->head : processes[0];
}

void task_exit(struct task *t, int status)
{
    task_fault_exit(t, status, 0);
}

void task_fault_exit(struct task *t, int status, uintptr_t addr)
{
    bool oom = t->proc->mm->space.oom;
    if (oom || status < 0)
        klog(oom ? KERN_ERR : KERN_INFO,
             "%s pid=%u comm=%s signal=%d addr=0x%lx pc=0x%lx",
             oom ? "OOM kill" : "fatal", t->proc->pid, t->comm,
             oom ? 9 : -status, addr, t->saved->pc);
    struct task *init = processes[0];
    // Snapshot only groups whose last outside parent link may disappear.
    unsigned *groups = NULL, room = 0, count = 0;
    if (tasks_stopped) {
        TASK_EACH(i)
            room += processes[i] && processes[i]->proc->stopped;
        tasks_stopped = room;
    }
    if (room)
        groups = kmalloc(room * sizeof *groups);
    for (unsigned i = 0; groups && i < task_end; i++) {
        struct task *m = processes[i];
        if (m && m->proc->stopped && !orphaned(m->proc->pgid))
            groups[count++] = m->proc->pgid;
    }
    t->status = status;
    retire_peers(t);
    bury(t);
    t = t->proc->head;
    trace_orphans(t);
    if (t->proc->mm->space.oom) {
        klog(KERN_ERR, "[COW] out of memory, SIGKILL");
        status = -9;
    }
    t->proc->stopped = 0;
    cgroup_leave(t->proc);
    if (t != init && pid_init(t->proc) && !t->proc->pidns->dead)
        pidns_kill(t);
    sem_exit(t->proc->pid);
    tty_release(t);
    timers_exit(t->proc);
    files_close(t, false);
    drop_image(t);
    t->status = status;
    if (t != init) {
        t->state = ZOMBIE;
        struct task *heir = reaper(t);
        while (t->proc->children) {
            struct task *child = t->proc->children;
            t->proc->children = child->proc->sibling;
            link_child(heir, child);
            if (child->proc->death_signal && child->proc->refs)
                signal_send(child, (struct siginfo){.signo = child->proc->death_signal, .pid = t->proc->pid});
            if (reapable(child) && child->proc->pidns == t->proc->pidns && t->proc->pidns->dead)
                task_reap(child);
            else if (reapable(child))
                signal_child(child, child->status >= 0 ? 1 : 2, child->status < 0 ? -child->status : child->status);
        }
        exit_notify(t);
    } else {
        // PID 1 persists as a kernel reaper after its boot payload returns.
        init->state = WAITING;
    }
    for (unsigned i = 0; i < count; i++)
        if (orphaned(groups[i])) {
            signal_group(groups[i], 1);
            signal_group(groups[i], 18);
        }
    kfree(groups);
    if (!init->proc->refs) {
        struct task **link = &init->proc->children;
        while (*link)
            if (reapable(*link))
                task_unlink(link);
            else
                link = &(*link)->proc->sibling;
    } else if (init->saved && !init->cpu && init->sleeping == CHILD) {
        task_ready(init);
    }
}
