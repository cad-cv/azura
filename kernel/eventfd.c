// Linux eventfd2 counters live on the shared open description.
#include "epoll.h"
#include <kernel/sysno.h>
#include <kernel/unix.h>
#include <kernel/fast.h>
#include <kernel/uring.h>

#define SEMAPHORE 1
#define MAX_COUNT (UINT64_MAX - 1)

struct counter {
    uint64_t value;
    bool semaphore;
    struct spin lock; // only while unwatched
    struct wait_queue changes;
    struct edges edges;
};

long event_create(struct task *t, unsigned value, unsigned flags)
{
    if (flags & ~(CLOEXEC | NONBLOCK | SEMAPHORE))
        return -EINVAL;
    int fd = install(t, NULL, (flags & ~SEMAPHORE) | 2);
    if (fd < 0)
        return fd;
    struct counter *c = kmalloc(sizeof *c);
    if (!c) {
        close_fd(t, fd);
        return -ENOMEM;
    }
    *c = (struct counter){.value = value, .semaphore = flags & SEMAPHORE};
    struct file *f = getfile(t, fd);
    f->counter = c;
    f->edges = &c->edges;
    return fd;
}

int event_events(struct file *f)
{
    uint64_t value = f->counter->value;
    return (value ? 1 : 0) | (value < MAX_COUNT ? 4 : 0);
}

// A completion from the kernel. Saturates like eventfd_signal on Linux.
void event_signal(struct file *f)
{
    struct counter *c = f->counter;
    if (c->value < MAX_COUNT)
        c->value++;
    wake_all(&c->changes);
    edge(&c->edges, POLL_IN);
}

static inline long transfer(struct task *t, struct file *f, uint64_t *a, bool fast)
{
    if (a[8] < SYS_read || a[8] > SYS_writev)
        return a[8] == SYS_getdents64 ? -ENOTDIR : a[8] == SYS_pread64 || a[8] == SYS_pwrite64 ? -ESPIPE : -EINVAL;
    struct space *space = &t->proc->mm->space;
    struct counter *c = f->counter;
    bool write = !(a[8] & 1);
    struct vector scalar = {a[1], a[2]}, *v = &scalar;
    static struct vector vec[1024];
    size_t count = 1, len = 0;
    if (!fast && a[8] >= SYS_readv) {
        count = a[2];
        if (!count)
            return 0;
        if (count > 1024)
            return -EINVAL;
        v = vec;
        if (stable_from_user(t, v, a[1], count * sizeof *v))
            return -EFAULT;
    }
    uint64_t word = 0;
    for (size_t i = 0; i < count; i++) {
        if (v[i].len > INT64_MAX - len)
            return -EINVAL;
        len += v[i].len;
    }
    if (len < sizeof word || (write && len != sizeof word))
        return -EINVAL;
    if (!write && !c->value)
        goto wait;
    if (!write)
        word = c->semaphore ? 1 : c->value;
    size_t offset = 0;
    for (size_t i = 0; offset < sizeof word; i++) {
        size_t n = sizeof word - offset;
        if (n > v[i].len)
            n = v[i].len;
        if (!n)
            continue;
        char *p = (char *)&word + offset;
        if (fast ? !user_fast(space, v[i].base, p, n, !write) :
            write ? copy_from_user(space, p, v[i].base, n) : copy_to_user(space, v[i].base, p, n))
            return -EFAULT;
        offset += n;
    }
    if (write) {
        if (word == UINT64_MAX)
            return -EINVAL;
        if (word > MAX_COUNT - c->value)
            goto wait;
        c->value += word;
    } else
        c->value -= word;
    if (!fast)
        wake_all(&c->changes);
    edge(&c->edges, write ? POLL_IN : POLL_OUT);
    return sizeof word;

wait:
    if (fast)
        return -EAGAIN;
    if (f->flags & NONBLOCK)
        return -EAGAIN;
    sleep_on(t, &c->changes, 0);
    return 0;
}

long event_io(struct task *t, struct file *f, uint64_t *a)
{
    return transfer(t, f, a, false);
}

// A failed copy leaves both the counter and the caller's buffer untouched.
static inline bool quick(struct task *t, uint64_t *a, struct file *f)
{
    if ((int)a[0] < 0 || a[2] != sizeof(uint64_t) || a[1] % PAGE_SIZE > PAGE_SIZE - sizeof(uint64_t) ||
        t->sleeping != NONE || t->temporary || t->wake || uring_armed)
        return false;
    if (!f || !f->counter || (f->flags & PATH_ONLY) || f->counter->changes.head || !edge_quiet(f->edges))
        return false;
    long result = transfer(t, f, a, true);
    if (result < 0)
        return false;
    a[0] = result;
    return true;
}

bool event_fast(struct task *t, uint64_t *a)
{
    return quick(t, a, getfile(t, a[0]));
}

// Watch links are immutable during a share, even for disabled watches.
// Each set can read the level and edge counts with just its own lock.
// Writers need all the locks, in address order, once per distinct set.
#define SETS 8 // depth of the spin lock checker, larger fanouts go exclusive
static unsigned locks(struct counter *c, struct spin **list)
{
    unsigned n = 0;
    for (struct watch *w = c->edges.watches; w; w = w->next) {
        struct spin *lock = &w->ep->lock;
        unsigned i = 0;
        while (i < n && (uintptr_t)list[i] < (uintptr_t)lock)
            i++;
        if (i < n && list[i] == lock)
            continue;
        if (n == SETS)
            return 0;
        for (unsigned j = n++; j > i; j--)
            list[j] = list[j - 1];
        list[i] = lock;
    }
    return n;
}

static bool fanout(struct task *t, uint64_t *a, struct file *f)
{
    struct spin *list[SETS];
    unsigned n = locks(f->counter, list), held = 0;
    while (held < n && spin_try(list[held], RANK_POLL))
        held++;
    bool done = n && held == n && quick(t, a, f);
    while (held)
        spin_unlock(list[--held]);
    return done;
}

bool event_shared(struct task *t, uint64_t *a, struct file *f)
{
    struct counter *c = f->counter;
    struct watch *w = c->edges.watches;
    if (w && w->next)
        return fanout(t, a, f);
    struct spin *lock = w ? &w->ep->lock : &c->lock;
    if (!spin_try(lock, RANK_POLL))
        return false;
    bool done = quick(t, a, f);
    spin_unlock(lock);
    return done;
}
