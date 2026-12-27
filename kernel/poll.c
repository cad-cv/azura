// epoll_pwait, ppoll and pselect6 share an absolute retry deadline. A sleeping
// poll links itself to every object it watches.
#include <kernel/sysno.h>
#include <kernel/driver.h>
#include <kernel/unix.h>
#include <kernel/signal.h>
#include <kernel/tty.h>
#include <kernel/anonfd.h>
#include <kernel/poll.h>
#include <kernel/notify.h>
#include <kernel/uring.h>
#define IN POLL_IN
#define OUT POLL_OUT
#define ERR POLL_ERR
#define HUP POLL_HUP
#define INVALID POLL_INVALID

static struct task *poller; // signalfd readiness depends on who asks
struct pollfd { int fd; short events, revents; };

static int level(struct file *f)
{
    if (!f || (f->flags & PATH_ONLY))
        return INVALID;
    if (f->socket)
        return unix_events(f->socket);
    if (f->ep)
        return epoll_ready(f->ep);
    if (f->counter)
        return event_events(f);
    if (f->ops)
        return f->ops->events(poller, f);
    if (f->notify)
        return notify_events(f);
    if (f->pidfd)
        return pidfd_events(f);
    if (f->uring)
        return uring_events(f);
    if (f->pipe)
        return pipe_events(f);
    if (f->tty)
        return tty_events(f);
    if (f->entry && f->entry->node->device == EVDEV)
        return input_events(f);
    if (f->entry && f->entry->node->device == CDEV)
        return cdev_events(f);
    return IN | OUT;
}

int poll_events(struct file *f)
{
    int mask = level(f);
    return mask | (mask & IN ? POLL_RDNORM : 0) | (mask & OUT ? POLL_WRNORM : 0);
}

// Readiness as t sees it, outside of a scan.
int poll_file(struct task *t, struct file *f)
{
    poller = t;
    epoll_pass();
    return poll_events(f);
}

// With rest set and nothing ready the task gets linked to all of them.
static int scan_poll(struct task *t, uint64_t *a, bool rest)
{
    if (a[1] > t->proc->fd_limit)
        return -EINVAL;
    // IRQ-masked scan finishes before sleeping. Keep 8 KiB off the EL1 stack.
    static struct pollfd fds[NFILE];
    size_t len = a[1] * sizeof *fds;
    if (len && copy_from_user(&t->proc->mm->space, fds, a[0], len))
        return -EFAULT;
    int total = 0;
    epoll_pass();
    for (unsigned i = 0; i < a[1]; i++) {
        struct pollfd *p = &fds[i];
        int mask = p->events | ERR | HUP | INVALID;
        p->revents = p->fd < 0 ? 0 : poll_events(getfile(t, p->fd)) & mask;
        total += !!p->revents;
    }
    if (len && copy_to_user(&t->proc->mm->space, a[0], fds, len))
        return -EFAULT;
    if (total || !rest)
        return total;
    if (!poll_reserve(t, a[1]))
        return -ENOMEM;
    for (unsigned i = 0; i < a[1]; i++)
        if (fds[i].fd >= 0)
            poll_add(t, getfile(t, fds[i].fd));
    return 0;
}

static int scan_select(struct task *t, uint64_t *a, bool rest, bool expired)
{
    int limit = a[0];
    if (limit < 0)
        return -EINVAL;
    if (!limit)
        return rest && !poll_reserve(t, 0) ? -ENOMEM : 0;
    if (limit > NFILE)
        limit = NFILE;
    size_t bytes = ((limit + 63) / 64) * 8;
    uint64_t sets[3][NFILE/64] = {0}, ready[3][NFILE/64] = {0};
    for (int i = 0; i < 3; i++)
        if (a[i + 1] && copy_from_user(&t->proc->mm->space, &sets[i], a[i + 1], bytes))
            return -EFAULT;
    int total = 0, watched = 0;
    epoll_pass();
    for (int fd = 0; fd < limit; fd++) {
        uint64_t bit = 1UL << (fd % 64);
        if (!((sets[0][fd / 64] | sets[1][fd / 64] | sets[2][fd / 64]) & bit))
            continue;
        watched++;
        int e = poll_events(getfile(t, fd));
        if (e & INVALID)
            return -EBADF;
        if ((sets[0][fd / 64] & bit) && (e & (IN | HUP | ERR))) {
            ready[0][fd / 64] |= bit;
            total++;
        }
        if ((sets[1][fd / 64] & bit) && (e & (OUT | ERR))) {
            ready[1][fd / 64] |= bit;
            total++;
        }
    }
    if (total || expired)
        for (int i = 0; i < 3; i++)
            if (a[i + 1] && copy_to_user(&t->proc->mm->space, a[i + 1], &ready[i], bytes))
                return -EFAULT;
    if (total || !rest)
        return total;
    if (!poll_reserve(t, watched))
        return -ENOMEM;
    for (int fd = 0; fd < limit; fd++)
        if ((sets[0][fd / 64] | sets[1][fd / 64] | sets[2][fd / 64]) >> (fd % 64) & 1)
            poll_add(t, getfile(t, fd));
    return 0;
}

// Result of a sleeping call if something is ready by now, zero otherwise.
long poll_ready(struct task *t)
{
    uint64_t *a = t->saved->x;
    poller = t;
    if (a[8] == SYS_pselect6)
        return scan_select(t, a, false, false);
    if (a[8] == SYS_ppoll)
        return scan_poll(t, a, false);
    struct file *f = getfile(t, a[0]);
    return f && f->ep ? epoll_scan(f->ep, t, a[1], a[2]) : 0;
}

long poll_call(struct task *t, uint64_t *a)
{
    bool select = a[8] == SYS_pselect6;
    poller = t;
    uintptr_t ptr = a[3], size = a[4];
    bool epoll = a[8] == SYS_epoll_pwait || a[8] == SYS_epoll_pwait2;
    struct file *f = NULL;
    if (epoll) {
        f = getfile(t, a[0]);
        if (!f)
            return -EBADF;
        if (!f->ep || (int)a[2] <= 0)
            return -EINVAL;
        ptr = a[4];
        size = a[5];
    } else if (select) {
        uint64_t pair[2] = {0};
        if (a[5] && copy_from_user(&t->proc->mm->space, pair, a[5], sizeof pair))
            return -EFAULT;
        ptr = pair[0];
        size = pair[1];
    }
    if (ptr) {
        uint64_t mask;
        if (size != 8)
            return -EINVAL;
        if (copy_from_user(&t->proc->mm->space, &mask, ptr, 8))
            return -EFAULT;
        signal_mask(t, mask);
    }
    uintptr_t timeout = a[epoll ? 3 : select ? 4 : 2];
    uint64_t deadline = t->deadline;
    enum call_form form = call_form(a);
    if (a[8] == SYS_epoll_pwait || form == FORM_MILLISECONDS) {
        if (!deadline && (int)timeout >= 0)
            deadline = monotonic_ns() + (int)timeout * 1000000UL;
    } else if (timeout && !deadline) {
        long ts[2];
        if (copy_from_user(&t->proc->mm->space, ts, timeout, sizeof ts))
            return -EFAULT;
        if (form == FORM_TIMEVAL && ts[1] >= 0) {
            ts[0] += ts[1] / 1000000;
            ts[1] = ts[1] % 1000000 * 1000;
        }
        if (ts[0] < 0 || (unsigned long)ts[1] >= 1000000000)
            return -EINVAL;
        uint64_t start = monotonic_ns() + ts[1];
        deadline = (uint64_t)ts[0] > (UINT64_MAX - start) / 1000000000 ?
            UINT64_MAX : start + ts[0] * 1000000000UL;
    }
    bool expired = deadline && monotonic_ns() >= deadline;
    int result = epoll ? epoll_scan(f->ep, t, a[1], a[2]) :
        select ? scan_select(t, a, !expired, expired) : scan_poll(t, a, !expired);
    if (result || expired) {
        t->deadline = 0;
        return result;
    }
    t->deadline = deadline;
    if (epoll)
        epoll_sleep(f->ep, t, deadline);
    else
        poll_sleep(t, deadline);
    return 0;
}
