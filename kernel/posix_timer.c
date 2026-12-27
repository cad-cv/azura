// POSIX per-process timers and the three setitimer clocks. timers_tick runs
// in every tick and alarms_expire at the exact time. A timer owns at most one queued signal, expirations
// until signal_take collects it count as overrun.
#include <kernel/sysno.h>
#include <kernel/ns.h>
#include <kernel/timer.h>

#define MAX_TIMERS 1024
enum { SIGEV_SIGNAL, SIGEV_NONE, SIGEV_THREAD, SIGEV_THREAD_ID = 4 };

struct posix_timer {
    struct posix_timer *next;
    int id, clock, notify, signo;
    unsigned tid;
    uint64_t value;
    struct alarm alarm;
    uint64_t overrun;
    int last;
    bool due, queued; // expired but not sent yet, sent but not taken yet
};

#define PERIOD_MIN 50000 // ns, a tiny interval must not take the machine over
static uint64_t next_alarm = UINT64_MAX; // no timer on a real clock is earlier

static void arm(uint64_t at, uint64_t period, uint64_t now)
{
    if (period && at < now + PERIOD_MIN)
        at = now + PERIOD_MIN;
    if (at < next_alarm)
        next_alarm = at;
    deadline_add(at);
}

void alarm_arm(const struct alarm *a)
{
    if (!a->expires || a->clock < 0 || a->clock == 2 || a->clock == 3)
        return;
    uint64_t base = a->clock == 0 || a->clock == 5 || a->clock == 8 || a->clock == 11 ? realtime_offset() : 0;
    arm(a->expires > base ? a->expires - base : 0, a->interval, a->interval ? monotonic_ns() : 0);
}

void alarms_reset(void)
{
    next_alarm = 0;
}

void alarms_expire(uint64_t now)
{
    if (now >= next_alarm)
        timers_tick(now);
    else
        deadline_add(next_alarm);
}

uint64_t alarm_advance(struct alarm *a)
{
    uint64_t now;
    if (!a->expires)
        return 0;
    if (clock_read(NULL, a->clock, &now)) {
        a->expires = 0; // the thread behind a CPU clock is gone
        return 0;
    }
    if (now < a->expires)
        return 0;
    if (!a->interval) {
        a->expires = 0;
        return 1;
    }
    uint64_t n = (now - a->expires) / a->interval + 1;
    a->expires += n * a->interval;
    return n;
}

int alarm_get(struct task *t, struct alarm *a, uintptr_t out)
{
    uint64_t now, left = 0;
    if (a->expires && !clock_read(NULL, a->clock, &now))
        left = a->expires > now ? a->expires - now : 1;
    struct timespec spec[2] = {ns_timespec(a->interval), ns_timespec(left)};
    return copy_to_user(&t->proc->mm->space, out, spec, sizeof spec);
}

long alarm_set(struct task *t, struct alarm *a, int clock, bool absolute, uintptr_t from, uintptr_t old)
{
    struct timespec spec[2];
    if (copy_from_user(&t->proc->mm->space, spec, from, sizeof spec))
        return -EFAULT;
    long interval = timespec_ns(&spec[0]), value = timespec_ns(&spec[1]);
    if (interval < 0 || value < 0)
        return -EINVAL;
    if (old && alarm_get(t, a, old))
        return -EFAULT;
    // A relative realtime timer does not follow clock_settime.
    if (!absolute && (clock == 0 || clock == 11))
        clock = 1;
    uint64_t now;
    long err = clock_read(NULL, clock, &now);
    if (err)
        return -ESRCH;
    *a = (struct alarm){clock, 0, interval};
    if (spec[1].sec || spec[1].nsec)
        a->expires = absolute ? (uint64_t)value : now + value;
    return 0;
}

static struct posix_timer *find(struct process *p, int id)
{
    struct posix_timer *m = p->timers;
    while (m && m->id != id)
        m = m->next;
    return m;
}

static struct task *receiver(struct process *p, struct posix_timer *m)
{
    if (m->notify != SIGEV_THREAD_ID)
        return p->head;
    struct task *t = proc_task(m->tid);
    return t && t->proc == p && t->saved ? t : NULL;
}

static void tick(struct process *p, struct posix_timer *m)
{
    uint64_t n = alarm_advance(&m->alarm);
    if (m->notify == SIGEV_NONE)
        return;
    alarm_arm(&m->alarm);
    if (n) {
        m->overrun += m->due || m->queued ? n : n - 1;
        m->due = !m->queued;
    }
    if (!m->due)
        return;
    struct task *t = receiver(p, m);
    struct siginfo info = {.signo = m->signo, .code = -2, .pad = 1};
    info.data[0] = (unsigned)m->id;
    info.data[1] = m->value;
    int r = t ? signal_queue(t, info, m->notify == SIGEV_THREAD_ID) : 0;
    // Busy standard signals and a full queue are retried on the next tick.
    m->due = r < 0;
    m->queued = r > 0;
    if (!r)
        m->overrun = 0;
}

void timer_taken(struct process *p, struct siginfo *info)
{
    struct posix_timer *m = find(p, info->data[0]);
    info->pad = 0;
    if (!m || !m->queued)
        return;
    m->overrun += alarm_advance(&m->alarm);
    m->last = m->overrun > INT32_MAX ? INT32_MAX : (int)m->overrun;
    m->overrun = 0;
    m->queued = false;
    info->data[0] = (unsigned)m->id | (uint64_t)m->last << 32;
}

void timers_exit(struct process *p)
{
    while (p->timers) {
        struct posix_timer *m = p->timers;
        p->timers = m->next;
        kfree(m);
    }
}

void timers_tick(uint64_t now)
{
    static const int signals[] = {14, 26, 27};
    next_alarm = UINT64_MAX;
    TASK_EACH(i) {
        struct task *t = processes[i];
        if (!t || t != t->proc->head || !t->proc->refs)
            continue;
        struct process *p = t->proc;
        for (struct posix_timer *m = p->timers; m; m = m->next)
            tick(p, m);
        for (unsigned k = 0; k < 3; k++) {
            struct itimer *it = &p->itimers[k];
            if (!it->expires)
                continue;
            struct cputime cpu = k ? process_time(p) : (struct cputime){0};
            uint64_t at = !k ? now : k == 1 ? cpu.user : cpu.user + cpu.system;
            if (it->expires > at) {
                if (!k)
                    arm(it->expires, it->interval, now);
                continue;
            }
            it->expires = it->interval ? at + it->interval - (at - it->expires) % it->interval : 0;
            if (!k && it->expires)
                arm(it->expires, it->interval, now);
            signal_send(t, (struct siginfo){.signo = signals[k], .code = 128});
        }
    }
    timerfd_tick();
}

static long timer_create(struct task *t, uint64_t *a)
{
    struct space *s = &t->proc->mm->space;
    struct { uint64_t value; int signo, notify, tid, pad; } event = {.signo = 14};
    int clock = a[0];
    uint64_t now;
    if (a[1] && copy_from_user(s, &event, a[1], sizeof event))
        return -EFAULT;
    if (clock_read(t, clock, &now))
        return -EINVAL;
    if (clock >= 4 && clock != 7 && clock != 11)
        return -EOPNOTSUPP;
    // Store the caller's own CPU clocks under IDs that name it.
    if (clock == 2 || (clock < 0 && !~(clock >> 3) && !(clock & 4)))
        clock = (int)(~t->proc->pid << 3) | (clock == 2 ? 2 : clock & 3);
    else if (clock == 3 || (clock < 0 && !~(clock >> 3)))
        clock = (int)(~t->tid << 3) | 4 | (clock == 3 ? 2 : clock & 3);
    else if (clock < 0)
        clock = (int)(~pid_in(t, ~(clock >> 3)) << 3) | (clock & 7);
    if ((unsigned)event.notify > 4 || event.notify == 3)
        return -EINVAL;
    if (event.notify == SIGEV_THREAD_ID) {
        struct task *w = find_task(t, event.tid);
        if (!w || w->proc != t->proc || !w->saved)
            return -EINVAL;
    }
    if (event.notify != SIGEV_NONE && (event.signo < 1 || event.signo > 64))
        return -EINVAL;
    unsigned count = 0;
    for (struct posix_timer *m = t->proc->timers; m; m = m->next)
        count++;
    if (count >= MAX_TIMERS)
        return -EAGAIN;
    int id = t->proc->next_timer;
    while (find(t->proc, id))
        id = (id + 1) & INT32_MAX;
    if (copy_to_user(s, a[2], &id, sizeof id))
        return -EFAULT;
    struct posix_timer *m = kmalloc(sizeof *m);
    if (!m)
        return -EAGAIN;
    *m = (struct posix_timer){.next = t->proc->timers, .id = id, .clock = clock,
        .notify = event.notify, .signo = event.signo, .tid = event.tid,
        .value = a[1] ? event.value : (unsigned)id};
    t->proc->timers = m;
    t->proc->next_timer = (id + 1) & INT32_MAX;
    return 0;
}

long timer_call(struct task *t, uint64_t *a)
{
    if (a[8] == SYS_timer_create)
        return timer_create(t, a);
    struct process *p = t->proc;
    struct posix_timer *m = find(p, a[0]);
    if (!m)
        return -EINVAL;
    switch (a[8]) {
    case SYS_timer_gettime:
        if (m->notify == SIGEV_NONE)
            alarm_advance(&m->alarm);
        return alarm_get(t, &m->alarm, a[1]);
    case SYS_timer_getoverrun: return m->last;
    case SYS_timer_settime: {
        if (!a[2] || (a[1] & ~1UL))
            return -EINVAL;
        long err = alarm_set(t, &m->alarm, m->clock, a[1] & 1, a[2], a[3]);
        if (err)
            return err;
        m->overrun = m->last = 0;
        m->due = false;
        tick(p, m); // an absolute time may already have passed
        return 0;
    }
    default:
        for (struct posix_timer **link = &p->timers; *link; link = &(*link)->next)
            if (*link == m) {
                *link = m->next;
                break;
            }
        kfree(m);
        return 0;
    }
}

static long microseconds(long *tv)
{
    struct timespec ts = {tv[0], tv[1] * 1000};
    return (unsigned long)tv[1] >= 1000000 ? -EINVAL : timespec_ns(&ts);
}

long itimer_call(struct task *t, uint64_t *a)
{
    struct space *s = &t->proc->mm->space;
    unsigned which = a[0];
    if (which > 2)
        return -EINVAL;
    struct itimer *it = &t->proc->itimers[which];
    uintptr_t out = a[a[8] == SYS_getitimer ? 1 : 2];
    struct cputime cpu = process_time(t->proc);
    uint64_t now = !which ? monotonic_ns() : which == 1 ? cpu.user : cpu.user + cpu.system;
    uint64_t left = it->expires > now ? it->expires - now : 0;
    long old[] = {it->interval / SECOND, it->interval % SECOND / 1000,
                  left / SECOND, left % SECOND / 1000};
    long new[4] = {0};
    if (call_form(a) == FORM_ALARM) { // seconds come and go in registers
        *it = (struct itimer){a[1] ? now + a[1] * SECOND : 0, 0};
        if (a[1])
            arm(it->expires, 0, now);
        return left && left < SECOND ? 1 : (left + SECOND / 2) / SECOND;
    }
    if (a[8] == SYS_setitimer && a[1] && copy_from_user(s, new, a[1], sizeof new))
        return -EFAULT;
    long value = microseconds(new + 2), interval = microseconds(new);
    if (value < 0 || interval < 0)
        return -EINVAL;
    if ((out || a[8] == SYS_getitimer) && copy_to_user(s, out, old, sizeof old))
        return -EFAULT;
    if (a[8] == SYS_setitimer)
        *it = (struct itimer){value ? now + value : 0, interval};
    if (a[8] == SYS_setitimer && value && !which)
        arm(it->expires, interval, now);
    return 0;
}
