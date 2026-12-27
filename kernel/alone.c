// System calls on state of the caller alone, without the kernel lock or a
// share: signal mask and actions, umask, tid address and robust list.
// task_alone is part of fast_call, so for all others this CPU is in EL0.
#include <kernel/sysno.h>
#include <kernel/fast.h>
#include <kernel/signal.h>

// The kernel lock belongs to whoever sends a signal. It stores the pending bit
// before it reads mask and action (the fence in generate), here it is the other
// way round. So one side sees the other, and the ordinary call starts afresh.
static bool woke(struct task *t, uint64_t mask)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return (__atomic_load_n(&t->pending, __ATOMIC_RELAXED) | __atomic_load_n(&t->proc->pending, __ATOMIC_RELAXED)) &
           mask;
}

// Half of a write must not stay behind: the ordinary call may read from there.
static bool whole(uintptr_t va, size_t len)
{
    return va % PAGE_SIZE <= PAGE_SIZE - len;
}

static bool sigmask(struct task *t, uint64_t *a)
{
    struct space *s = &t->proc->mm->space;
    uint64_t old = t->sigmask, new = old, set;
    if (a[3] != sizeof set || !whole(a[2], sizeof old))
        return false;
    if (a[1]) {
        if (!user_fast(s, a[1], &set, sizeof set, false))
            return false;
        set &= BLOCKABLE;
        switch ((int)a[0]) {
        case 0: new |= set; break;
        case 1: new &= ~set; break;
        case 2: new = set; break;
        default: return false;
        }
    }
    // The old mask may go where the new one came from. So that is the last step,
    // the ordinary call has to read the new one again.
    if (new != old)
        __atomic_store_n(&t->sigmask, new, __ATOMIC_RELAXED);
    if ((new != old && woke(t, ~new)) || (a[2] && !user_fast(s, a[2], &old, sizeof old, true))) {
        t->sigmask = old;
        return false;
    }
    a[0] = 0;
    return true;
}

// Threads share the table. An action that ignores drops what is pending, and
// how a child ends depends on two fields of SIGCHLD, so both go the long way.
static bool action(struct task *t, uint64_t *a)
{
    struct space *s = &t->proc->mm->space;
    unsigned sig = a[0];
    if (!sig || sig > 64 || a[3] != 8 || t->proc->refs != 1)
        return false;
    struct signal_action new, *own = &t->proc->actions[sig];
    if (a[1]) {
        if (!(BIT_SIG(sig) & BLOCKABLE) || !user_fast(s, a[1], &new, sizeof new, false) || sig == 17 ||
            new.handler == 1 || (!new.handler && (sig == 18 || sig == 23 || sig == 28)))
            return false;
        new.mask &= BLOCKABLE;
    }
    if (a[2] && (!whole(a[2], sizeof *own) || !user_fast(s, a[2], own, sizeof *own, true)))
        return false;
    if (a[1])
        *own = new;
    a[0] = 0;
    return true;
}

bool task_alone(struct task *t, uint64_t *a)
{
    struct process *p = t->proc;
    switch (a[8]) {
    case SYS_set_tid_address:
        t->clear_tid = a[0];
        a[0] = t->tid;
        return true;
    case SYS_set_robust_list:
        if (a[1] != 24)
            return false;
        t->robust = a[0];
        a[0] = 0;
        return true;
    case SYS_rt_sigaction: return action(t, a);
    case SYS_rt_sigprocmask: return sigmask(t, a);
    case SYS_getpgid: case SYS_getsid:
        if ((int)a[0] && (unsigned)a[0] != p->pid)
            return false;
        a[0] = a[8] == SYS_getpgid ? p->pgid : p->sid;
        return true;
    case SYS_umask:
        a[0] = __atomic_exchange_n(&p->fs->umask, a[0] & 0777, __ATOMIC_RELAXED);
        return true;
    default: return false;
    }
}
