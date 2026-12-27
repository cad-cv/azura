// Process descriptors: pidfd_open, pidfd_send_signal, pidfd_getfd and clone.
// A description names a process by PID and serial, so it never follows reuse.
#include <kernel/sysno.h>
#include <kernel/ns.h>
#include <kernel/signal.h>
#include <kernel/unix.h>
#include <kernel/poll.h>

struct task *pidfd_task(struct file *f)
{
    struct task *t = proc_task(f->pidfd);
    return t && t == t->proc->head && t->proc->serial == f->pid_serial ? t : NULL;
}

// Exit and reaping of one process. It outlives the process while descriptors
// remain, so a later process in the same slot raises no edge on them.
struct pidwatch {
    unsigned refs; // the process and every description
    struct edges edges;
};

static void put(struct pidwatch *w)
{
    if (!--w->refs)
        kfree(w);
}

void pidfd_edge(struct process *p, unsigned events)
{
    if (p->watch)
        edge(&p->watch->edges, events);
}

// The slot is about to be free.
void pidfd_reaped(struct process *p)
{
    if (!p->watch)
        return;
    edge(&p->watch->edges, POLL_HUP);
    put(p->watch);
    p->watch = NULL;
}

void pidfd_close(struct file *f)
{
    put(f->watch);
}

void pidfd_bind(struct file *f, struct process *p, unsigned pid)
{
    f->pidfd = pid;
    f->pid_serial = p->serial;
    if (!p->watch) {
        p->watch = f->watch;
        p->watch->refs++;
    }
}

// Without a target the descriptor names nobody until pidfd_bind.
int pidfd_create(struct task *t, struct task *target, unsigned flags)
{
    struct pidwatch *w = target ? target->proc->watch : NULL;
    if (!w) {
        w = kmalloc(sizeof *w);
        if (!w)
            return -ENOMEM;
        *w = (struct pidwatch){0};
    }
    w->refs++;
    int fd = install(t, NULL, CLOEXEC | 2 | (flags & NONBLOCK));
    if (fd < 0) {
        put(w);
        return fd;
    }
    struct file *f = getfile(t, fd);
    f->pidfd = ~0u; // no process has this PID
    f->watch = w;
    f->edges = &w->edges;
    if (target)
        pidfd_bind(f, target->proc, target->proc->pid);
    return fd;
}

// Readable once the whole group has exited, hung up after it is reaped.
int pidfd_events(struct file *f)
{
    struct task *t = pidfd_task(f);
    return !t ? 1 | 16 : t->proc->refs || t->proc->lingering ? 0 : 1;
}

static struct task *target_of(struct file *f)
{
    if (f->pidfd)
        return pidfd_task(f);
    // An open /proc/PID directory also names a process.
    struct task *t = f->entry && f->entry->node->pid && f->entry->parent && mounted(f->entry->parent)
        ? proc_task(f->entry->node->pid) : NULL;
    return t && t == t->proc->head ? t : NULL;
}

static long send(struct task *p, struct file *f, uint64_t *a)
{
    unsigned sig = a[1];
    if (a[3])
        return -EINVAL;
    if (!f->pidfd && !(f->entry && f->entry->node->pid && f->entry->parent && mounted(f->entry->parent)))
        return -EBADF;
    struct task *t = target_of(f);
    struct siginfo info = {.signo = sig, .pid = p->proc->pid, .uid = p->uid};
    if (a[2]) {
        if (copy_from_user(&p->proc->mm->space, &info, a[2], sizeof info))
            return -EFAULT;
        if (info.signo != (int)sig)
            return -EINVAL;
        if ((!t || t->proc != p->proc) && (info.code >= 0 || info.code == -6))
            return -EPERM;
    }
    if (sig > 64)
        return -EINVAL;
    if (!t)
        return -ESRCH;
    if (!may_signal(p, t, sig))
        return -EPERM;
    return pid_immune(p, t, sig) ? 0 : signal_send(t, info);
}

long pidfd_call(struct task *t, uint64_t *a)
{
    if (a[8] == SYS_pidfd_open) {
        if ((int)a[0] <= 0 || (a[1] & ~(uint64_t)NONBLOCK))
            return -EINVAL;
        struct task *target = find_task(t, (unsigned)a[0]);
        if (!target)
            return -ESRCH;
        // A thread that is no leader has no descriptor of its own.
        return target != target->proc->head ? -EINVAL : pidfd_create(t, target, a[1]);
    }
    struct file *f = getfile(t, a[0]);
    if (!f)
        return -EBADF;
    if (a[8] == SYS_pidfd_send_signal)
        return send(t, f, a);
    if (a[2])
        return -EINVAL;
    if (!f->pidfd)
        return -EBADF;
    struct task *target = pidfd_task(f);
    if (!target || !target->proc->refs)
        return -ESRCH;
    if (!trace_allowed(t, target))
        return -EPERM;
    struct file *other = getfile(target, a[1]);
    return other ? bind_fd(t, 0, other, true) : -EBADF;
}
