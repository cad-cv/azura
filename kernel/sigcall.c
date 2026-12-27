// Linux arm64 signal syscalls, including timed waits.
// signal_call operates on saved arguments while interrupts remain masked.
#include <kernel/sysno.h>
#include <kernel/timer.h>
#include <kernel/ns.h>

static long sigmask(struct task *t, uint64_t *a)
{
    uint64_t mask = t->sigmask, set;
    if (a[3] != sizeof set)
        return -EINVAL;
    if (a[1]) {
        if (copy_from_user(&t->proc->mm->space, &set, a[1], sizeof set))
            return -EFAULT;
        set &= ~((1UL << 8) | (1UL << 18)); // SIGKILL and SIGSTOP
        switch ((int)a[0]) {
        case 0: mask |= set; break;
        case 1: mask &= ~set; break;
        case 2: mask = set; break;
        default: return -EINVAL;
        }
    }
    if (a[2] && copy_to_user(&t->proc->mm->space, a[2], &t->sigmask, sizeof mask))
        return -EFAULT;
    t->sigmask = mask;
    return 0;
}

static long action(struct task *t, uint64_t *a)
{
    unsigned sig = a[0];
    if (!sig || sig > 64 || a[3] != 8 || (a[1] && !(BIT_SIG(sig) & BLOCKABLE)))
        return -EINVAL;
    struct signal_action new;
    if (a[1] && copy_from_user(&t->proc->mm->space, &new, a[1], sizeof new))
        return -EFAULT;
    if (a[2] && copy_to_user(&t->proc->mm->space, a[2], &t->proc->actions[sig], sizeof new))
        return -EFAULT;
    if (a[1]) {
        new.mask &= BLOCKABLE;
        t->proc->actions[sig] = new;
        if (new.handler == 1 || (!new.handler && (sig == 17 || sig == 18 || sig == 23 || sig == 28)))
            signal_discard(t, sig);
    }
    return 0;
}

static long send(struct task *t, uint64_t *a)
{
    int nr = a[8], id = a[0], sig = a[nr == SYS_tgkill ? 2 : 1];
    if ((unsigned)sig > 64 || (nr != SYS_kill && id <= 0))
        return -EINVAL;
    if (nr == SYS_tgkill && (int)a[1] <= 0)
        return -EINVAL;
    // Numbers of the caller's namespace, zero names nobody.
    unsigned pid = 0, tid = 0, group = 0;
    if (nr == SYS_tkill || nr == SYS_tgkill)
        tid = pid_in(t, nr == SYS_tgkill ? a[1] : a[0]);
    if (id > 0 && nr != SYS_tkill)
        pid = pid_in(t, id);
    if (id < -1)
        group = pid_in(t, 0u - (unsigned)id);
    if ((id > 0 && nr != SYS_tkill && !pid) || (id < -1 && !group) || ((nr == SYS_tkill || nr == SYS_tgkill) && !tid))
        return -ESRCH;
    struct siginfo info = {.pid=t->proc->pid, .uid=t->uid, .code=nr == SYS_kill ? 0 : -6};
    if (nr == SYS_rt_sigqueueinfo) {
        if (copy_from_user(&t->proc->mm->space, &info, a[2], sizeof info))
            return -EFAULT;
        if ((info.code >= 0 || info.code == -6) && pid != t->proc->pid)
            return -EPERM;
    }
    info.signo = sig;
    info.pad = 0; // marks signals of kernel timers
    int result = -ESRCH;
    for (unsigned i = 0; i < task_end; i++) {
        struct task *p = processes[i];
        if (!p)
            continue;
        if (nr == SYS_tkill || nr == SYS_tgkill) {
            if (p->saved && p->tid == tid && (nr == SYS_tkill || p->proc->pid == pid))
                return !may_signal(t, p, sig) ? -EPERM : pid_immune(t, p, sig) ? 0 : signal_direct(p, info);
            continue;
        }
        if (p != p->proc->head)
            continue;
        if (id > 0     ? p->proc->pid != pid
            : id == -1 ? p->proc == t->proc || p->proc == pidns_of(t)->init || p->proc->pid == 1 ||
                             !pid_visible(pidns_of(t), p)
                       : p->proc->pgid != (id ? group : t->proc->pgid))
            continue;
        int r = !may_signal(t, p, sig) ? -EPERM : pid_immune(t, p, sig) ? 0 : signal_send(p, info);
        if (id == -1 && r == -EPERM)
            r = 0; // a broadcast skips what it may not reach
        if (result)
            result = r;
    }
    return result;
}

long signal_call(struct task *t, uint64_t *a)
{
    uint64_t mask;
    switch (a[8]) {
    case SYS_getitimer: case SYS_setitimer: return itimer_call(t, a);
    case SYS_kill: case SYS_tkill: case SYS_tgkill: case SYS_rt_sigqueueinfo: return send(t, a);
    case SYS_sigaltstack: return altstack_call(t, a);
    case SYS_rt_sigaction: return action(t, a);
    case SYS_rt_sigprocmask: return sigmask(t, a);
    case SYS_rt_sigpending:
        if (a[1] != 8)
            return -EINVAL;
        mask = pending(t) & t->sigmask;
        return copy_to_user(&t->proc->mm->space, a[0], &mask, 8);
    }
    if (a[a[8] == SYS_rt_sigsuspend ? 1 : 3] != 8)
        return -EINVAL;
    if (copy_from_user(&t->proc->mm->space, &mask, a[0], 8))
        return -EFAULT;
    if (a[8] == SYS_rt_sigsuspend) {
        signal_mask(t, mask);
        t->sleeping = SUSPEND;
    } else {
        if (a[2]) {
            struct timespec ts;
            if (copy_from_user(&t->proc->mm->space, &ts, a[2], sizeof ts))
                return -EFAULT;
            long ns = timespec_ns(&ts);
            if (ns < 0)
                return -EINVAL;
            t->wake = monotonic_ns() + ns;
        }
        t->waitset = mask & BLOCKABLE;
        t->sleeping = SIGWAIT;
    }
    t->state = WAITING;
    return -EINTR;
}
