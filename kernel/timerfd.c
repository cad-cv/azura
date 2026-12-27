// timerfd: a counter of expirations behind a descriptor.
#include <kernel/sysno.h>
#include <kernel/anonfd.h>
#include <kernel/poll.h>
#include <kernel/timer.h>

struct timerfd {
    struct timerfd *next;
    struct edges edges;
    int clock;
    struct alarm alarm;
    uint64_t count;
    bool cancel, cancelled;
    struct wait_queue readers;
};
static struct timerfd *timers;

static void update(struct timerfd *m)
{
    uint64_t n = alarm_advance(&m->alarm);
    alarm_arm(&m->alarm);
    if (!n)
        return;
    m->count += n;
    edge(&m->edges, POLL_IN);
    wake_all(&m->readers);
}

static long timerfd_read(struct task *t, struct file *f, void *buf, size_t len, struct wait_queue **q)
{
    (void)t;
    struct timerfd *m = f->data;
    if (len < 8)
        return -EINVAL;
    update(m);
    if (m->cancelled) {
        m->cancelled = false;
        m->count = 0;
        return -ECANCELED;
    }
    if (!m->count) {
        *q = &m->readers;
        return -EAGAIN;
    }
    memcpy(buf, &m->count, 8);
    m->count = 0;
    return 8;
}

static int timerfd_events(struct task *t, struct file *f)
{
    (void)t;
    struct timerfd *m = f->data;
    return m->count || m->cancelled;
}

static void timerfd_release(struct file *f)
{
    struct timerfd **link = &timers;
    while (*link != f->data)
        link = &(*link)->next;
    *link = (*link)->next;
}

static const struct anon_ops ops = {"anon_inode:[timerfd]", timerfd_read, timerfd_events,
                                    timerfd_release, false, NULL};

void timerfd_tick(void)
{
    for (struct timerfd *m = timers; m; m = m->next)
        update(m);
}

void timerfd_clock_set(void)
{
    for (struct timerfd *m = timers; m; m = m->next)
        if (m->cancel && m->alarm.expires) {
            m->cancelled = true;
            edge(&m->edges, POLL_IN);
            wake_all(&m->readers);
        }
}

long timerfd_call(struct task *t, uint64_t *a)
{
    if (a[8] == SYS_timerfd_create) {
        int clock = a[0];
        if ((a[1] & ~(unsigned long)(CLOEXEC | NONBLOCK)) ||
            (clock != 0 && clock != 1 && clock != 7 && clock != 8 && clock != 9))
            return -EINVAL;
        if (clock > 7 && !capable(t, CAP_WAKE_ALARM))
            return -EPERM;
        struct timerfd *m = kmalloc(sizeof *m);
        if (!m)
            return -ENOMEM;
        *m = (struct timerfd){.clock = clock};
        int fd = anon_install(t, &ops, m, a[1]);
        if (fd < 0)
            return fd;
        getfile(t, fd)->edges = &m->edges;
        m->next = timers;
        timers = m;
        return fd;
    }
    if (a[8] == SYS_timerfd_settime && (a[1] & ~3UL))
        return -EINVAL;
    struct file *f = getfile(t, a[0]);
    if (!f)
        return -EBADF;
    if (f->ops != &ops)
        return -EINVAL;
    struct timerfd *m = f->data;
    update(m);
    if (a[8] == SYS_timerfd_gettime)
        return alarm_get(t, &m->alarm, a[1]);
    int clock = m->clock == 8 ? 0 : m->clock;
    long err = alarm_set(t, &m->alarm, clock, a[1] & 1, a[2], a[3]);
    if (err)
        return err;
    m->count = 0;
    m->cancel = a[1] == 3 && !clock;
    m->cancelled = false;
    update(m); // an absolute time may already have passed
    return 0;
}
