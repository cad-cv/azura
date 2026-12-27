// signalfd4: read pending signals of the calling thread and its process.
// signalfd_notify runs after each queued signal and wakes readers.
#include <kernel/anonfd.h>
#include <kernel/poll.h>
#include <kernel/timer.h>

struct signalfd {
    struct signalfd *next;
    struct edges edges;
    uint64_t mask;
};
static struct signalfd *all;
static struct wait_queue readers;

struct record {
    unsigned signo;
    int error, code;
    unsigned pid, uid;
    int fd;
    unsigned tid, band, overrun, trapno;
    int status, value;
    uint64_t ptr, utime, stime, addr;
    uint16_t addr_lsb, pad2;
    int syscall;
    uint64_t call_addr;
    unsigned arch;
    unsigned char pad[28];
};
_Static_assert(sizeof(struct record) == 128, "signalfd ABI");

static struct record convert(struct siginfo *i)
{
    struct record r = {.signo = i->signo, .error = i->error, .code = i->code};
    int sig = i->signo;
    if (i->code == -2) { // SI_TIMER
        r.tid = i->data[0];
        r.overrun = i->data[0] >> 32;
        r.ptr = i->data[1];
        r.value = r.ptr;
    } else if (i->code > 0 && i->code < 128 && sig == 17) {
        r.pid = i->pid;
        r.uid = i->uid;
        r.status = i->status;
    } else if (i->code > 0 && i->code < 128 && (sig == 4 || sig == 5 || sig == 7 || sig == 8 || sig == 11)) {
        r.addr = i->addr;
    } else {
        r.pid = i->pid;
        r.uid = i->uid;
        if (i->code < 0 && i->code != -6) { // queued with a value
            r.ptr = i->data[1];
            r.value = r.ptr;
        }
    }
    return r;
}

static long signalfd_read(struct task *t, struct file *f, void *buf, size_t len, struct wait_queue **q)
{
    uint64_t mask = ((struct signalfd *)f->data)->mask;
    struct record *r = buf;
    struct siginfo info;
    size_t n = 0;
    if (len < sizeof *r)
        return -EINVAL;
    while ((n + 1) * sizeof *r <= len && signal_take(t, mask, &info))
        r[n++] = convert(&info);
    if (!n) {
        *q = &readers;
        return -EAGAIN;
    }
    return n * sizeof *r;
}

static int signalfd_events(struct task *t, struct file *f)
{
    return t && (pending(t) & ((struct signalfd *)f->data)->mask) ? 1 : 0;
}

static void signalfd_release(struct file *f)
{
    struct signalfd **link = &all;
    while (*link != f->data)
        link = &(*link)->next;
    *link = (*link)->next;
}

static const struct anon_ops ops = {"anon_inode:[signalfd]", signalfd_read, signalfd_events,
                                    signalfd_release, true, NULL};

bool signalfd_any(void) { return all; }

void signalfd_notify(void)
{
    if (!all)
        return;
    for (struct signalfd *s = all; s; s = s->next)
        edge(&s->edges, POLL_IN);
    wake_all(&readers);
}

long signalfd_call(struct task *t, uint64_t *a)
{
    uint64_t mask;
    if (a[2] != 8 || (a[3] & ~(unsigned long)(CLOEXEC | NONBLOCK)))
        return -EINVAL;
    if (copy_from_user(&t->proc->mm->space, &mask, a[1], sizeof mask))
        return -EFAULT;
    mask &= BLOCKABLE;
    if ((int)a[0] == -1) {
        struct signalfd *s = kmalloc(sizeof *s);
        if (!s)
            return -ENOMEM;
        *s = (struct signalfd){.mask = mask};
        int fd = anon_install(t, &ops, s, a[3]);
        if (fd < 0)
            return fd;
        getfile(t, fd)->edges = &s->edges;
        s->next = all;
        all = s;
        return fd;
    }
    struct file *f = getfile(t, a[0]);
    if (!f)
        return -EBADF;
    if (f->ops != &ops)
        return -EINVAL;
    ((struct signalfd *)f->data)->mask = mask;
    signalfd_notify(); // the new mask may match what is pending
    return (int)a[0];
}
