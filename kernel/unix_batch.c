// sendmmsg and recvmmsg on top of the single-message path. A sleeping call
// restarts, so t->batch counts the messages that are already complete.
#include <kernel/sysno.h>
#include <kernel/unix.h>

#define WAITFORONE 0x10000

// struct mmsghdr is a 56-byte msghdr followed by the length and padding.
static uintptr_t slot(uint64_t *a, unsigned i)
{
    return a[1] + 64UL * i;
}

// Arguments of the equivalent sendmsg or recvmsg for the current message.
void batch_args(struct task *t, uint64_t *a, uint64_t *one)
{
    memset(one, 0, 9 * sizeof *one);
    one[0] = a[0];
    one[1] = slot(a, t->batch);
    one[2] = a[3];
    one[8] = a[8] == SYS_sendmmsg ? SYS_sendmsg : SYS_recvmsg;
    if (a[8] == SYS_recvmmsg) {
        one[2] &= ~(uint64_t)WAITFORONE;
        if ((a[3] & WAITFORONE) && t->batch)
            one[2] |= DONTWAIT;
    }
}

static int finish(struct task *t, uint64_t *a, unsigned len)
{
    int err = copy_to_user(&t->proc->mm->space, slot(a, t->batch) + 56, &len, sizeof len);
    t->progress = 0;
    t->batch += !err;
    return err;
}

// A signal or lost buffer ends the call. Completed messages, and bytes a
// waiting receive already consumed, must still be reported.
long batch_interrupted(struct task *t, long error)
{
    if (t->saved->x[8] == SYS_recvmmsg && t->progress)
        finish(t, t->saved->x, t->progress);
    long done = t->batch;
    t->batch = 0;
    return done ? done : error;
}

static int remaining(struct task *t, uint64_t *a)
{
    uint64_t now = monotonic_ns(), left = t->deadline > now ? t->deadline - now : 0;
    uint64_t ts[2] = {left / 1000000000, left % 1000000000};
    return copy_to_user(&t->proc->mm->space, a[4], ts, sizeof ts);
}

long batch_call(struct task *t, struct file *f, uint64_t *a)
{
    bool receive = a[8] == SYS_recvmmsg;
    struct local *s = f->socket;
    unsigned count = a[2];
    if (!receive && count > 1024)
        count = 1024;
    if (receive && a[4] && !t->deadline) {
        long ts[2];
        if (copy_from_user(&t->proc->mm->space, ts, a[4], sizeof ts))
            return -EFAULT;
        if (ts[0] < 0 || (unsigned long)ts[1] >= 1000000000)
            return -EINVAL;
        uint64_t now = monotonic_ns();
        t->deadline = (uint64_t)ts[0] > (UINT64_MAX - now) / 1000000000 - 1
                          ? UINT64_MAX : now + ts[0] * 1000000000UL + ts[1];
    }
    if (receive && !t->batch && !t->progress && s->error) {
        long err = -s->error;
        s->error = 0;
        return err;
    }
    long err = 0;
    while (t->batch < count) {
        uint64_t one[9];
        batch_args(t, a, one);
        err = unix_io(t, f, one);
        if (t->state == WAITING)
            return 0;
        if (err < 0 || (err = finish(t, a, err)))
            break;
        // As on Linux, a timeout only ends the call after a message.
        if (receive && a[4] && monotonic_ns() >= t->deadline)
            break;
    }
    unsigned done = t->batch;
    t->batch = 0;
    if (!done)
        return err;
    if (receive && err && err != -EAGAIN)
        s->error = -err;
    if (receive && a[4] && remaining(t, a))
        return -EFAULT;
    return done;
}
