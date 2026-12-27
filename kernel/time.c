// Clocks, sleeps and setting the wall time. Monotonic time is the hardware
// counter, realtime adds an offset that starts from the real-time clock and that
// clock_settime moves. CPU clocks combine the scheduler's charges with the
// time a task on another CPU has run since.
#include <kernel/sysno.h>
#include <kernel/ns.h>
#include <kernel/timer.h>
#include <kernel/smp.h>
#include <kernel/vdso.h>

uint64_t monotonic_ns(void)
{
    return scale_ticks(&vdso_page.data, counter_read());
}

// Programs read the offset from the vDSO page, one store changes it. It is
// zero until somebody asks. A flag for that would share its cache line with
// what other CPUs write, and every read of a file comes here.
uint64_t realtime_offset(void)
{
    uint64_t wall = __atomic_load_n(&vdso_page.data.wall, __ATOMIC_RELAXED);
    if (!wall)
        __atomic_store_n(&vdso_page.data.wall, wall = rtc_seconds() * SECOND - monotonic_ns(), __ATOMIC_RELAXED);
    return wall;
}

long timespec_ns(const struct timespec *ts)
{
    if (ts->sec < 0 || (unsigned long)ts->nsec >= SECOND ||
        (unsigned long)ts->sec > (INT64_MAX - ts->nsec) / SECOND)
        return -EINVAL;
    return ts->sec * SECOND + ts->nsec;
}

struct timespec ns_timespec(uint64_t ns)
{
    return (struct timespec){ns / SECOND, ns % SECOND};
}

// What the scheduler has not charged yet. Another CPU cannot be inside the
// kernel, so it is in EL0 or has left it and waits for the lock.
static void running(struct cpu *c, struct cputime *sum)
{
    uint64_t now = monotonic_ns();
    if (c == this_cpu())
        sum->system += now - c->system_start;
    else {
        uint64_t elapsed = (c->user ? now : c->left) - c->resumed, fast = cpu_fast(c, elapsed);
        sum->user += elapsed - fast;
        sum->system += fast;
    }
}

struct cputime process_time(struct process *p)
{
    struct cputime sum = {p->user_ns, p->system_ns};
    for (unsigned i = 0; i < cpu_count; i++)
        if (cpus[i].current && cpus[i].current->proc == p)
            running(&cpus[i], &sum);
    return sum;
}

static struct cputime task_time(struct task *t)
{
    struct cputime sum = {t->user_ns, t->system_ns};
    for (unsigned i = 0; i < cpu_count; i++)
        if (cpus[i].current == t)
            running(&cpus[i], &sum);
    return sum;
}

// Linux packs ~pid << 3, a thread flag and PROF, VIRT or SCHED into the ID.
static long cpu_clock(struct task *caller, int clock, uint64_t *ns)
{
    unsigned id = ~(clock >> 3), kind = clock & 3;
    bool thread = clock & 4;
    struct task *t = !id ? caller : caller ? find_task(caller, id) : proc_task(id);
    if (kind == 3 || !t || !t->proc->refs || (thread ? !t->saved : id && t != t->proc->head) ||
        (thread && caller && t->proc != caller->proc))
        return -EINVAL;
    struct cputime sum = thread ? task_time(t) : process_time(t->proc);
    *ns = kind == 1 ? sum.user : sum.user + sum.system;
    return 0;
}

long clock_read(struct task *caller, int clock, uint64_t *ns)
{
    if (clock < 0)
        return cpu_clock(caller, clock, ns);
    switch (clock) {
    case 0: case 5: case 8: case 11: // REALTIME, _COARSE, _ALARM, TAI with no leap table
        *ns = realtime_offset() + monotonic_ns();
        return 0;
    case 1: case 4: case 6: case 7: case 9: // MONOTONIC, _RAW, _COARSE, BOOTTIME, _ALARM
        *ns = monotonic_ns();
        return 0;
    case 2: return cpu_clock(caller, ~7 | 2, ns);
    case 3: return cpu_clock(caller, ~7 | 6, ns);
    default: return -EINVAL;
    }
}

// clock_settime, gettimeofday and settimeofday. Absolute realtime sleeps
// follow the new time, everything else keeps its monotonic deadline.
long clock_set_call(struct task *t, uint64_t *a)
{
    struct space *s = &t->proc->mm->space;
    struct timespec ts;
    int zone[2] = {0};
    if (a[8] == SYS_gettimeofday) {
        ts = ns_timespec(realtime_offset() + monotonic_ns());
        ts.nsec /= 1000;
        return (a[0] && copy_to_user(s, a[0], &ts, sizeof ts)) ||
               (a[1] && copy_to_user(s, a[1], zone, sizeof zone)) ? -EFAULT : 0;
    }
    if (a[8] == SYS_clock_settime && a[0]) {
        uint64_t ignored;
        return clock_read(t, a[0], &ignored) || (int)a[0] > 0 ? -EINVAL : -EPERM;
    }
    uintptr_t from = a[a[8] == SYS_clock_settime];
    if ((a[8] == SYS_clock_settime || from) && copy_from_user(s, &ts, from, sizeof ts))
        return -EFAULT;
    if (a[8] == SYS_settimeofday) {
        if (a[1] && copy_from_user(s, zone, a[1], sizeof zone))
            return -EFAULT;
        if (from && (unsigned long)ts.nsec >= 1000000)
            return -EINVAL;
        if (from)
            ts.nsec *= 1000;
    }
    long value = from || a[8] == SYS_clock_settime ? timespec_ns(&ts) : 0;
    if (value < 0)
        return -EINVAL;
    if (!capable(t, CAP_SYS_TIME))
        return -EPERM;
    if (a[8] == SYS_settimeofday && !from)
        return 0; // The kernel keeps no time zone.
    uint64_t now = monotonic_ns();
    if ((uint64_t)value < now)
        return -EINVAL; // As on Linux, realtime cannot fall behind the uptime.
    long delta = value - now - realtime_offset();
    __atomic_store_n(&vdso_page.data.wall, vdso_page.data.wall + delta, __ATOMIC_RELAXED);
    for (unsigned i = 0; i < task_end; i++) {
        struct task *w = processes[i];
        if (w && w->wall && w->wake)
            w->wake = delta >= (long)w->wake ? 1 : w->wake - delta;
    }
    timerfd_clock_set();
    deadline_reset();
    return 0;
}

long time_call(struct task *t, uint64_t *a)
{
    struct space *s = &t->proc->mm->space;
    struct timespec ts;
    int clock = a[8] == SYS_nanosleep ? 1 : (int)a[0];
    uint64_t now;
    long err = clock_read(t, clock, &now);
    if (err)
        return err;
    if (a[8] == SYS_clock_getres) {
        if (clock == 8 || clock == 9)
            return -EINVAL; // No RTC driver, so alarm clocks cannot wake anything.
        uint64_t freq = counter_frequency();
        ts = (struct timespec){0, (SECOND + freq - 1) / freq};
        return a[1] ? copy_to_user(s, a[1], &ts, sizeof ts) : 0;
    }
    if (a[8] == SYS_clock_gettime) {
        ts = ns_timespec(now);
        return copy_to_user(s, a[1], &ts, sizeof ts);
    }
    if (clock == 3)
        return -EINVAL;
    if (clock != 0 && clock != 1 && clock != 7 && clock != 11)
        return -EOPNOTSUPP;
    unsigned flags = a[8] == SYS_nanosleep ? 0 : a[1];
    if (flags > 1)
        return -EINVAL;
    if (copy_from_user(s, &ts, a[a[8] == SYS_nanosleep ? 0 : 2], sizeof ts))
        return -EFAULT;
    long ns = timespec_ns(&ts);
    if (ns < 0)
        return -EINVAL;
    bool wall = flags && (clock == 0 || clock == 11);
    if (flags) {
        uint64_t base = wall ? realtime_offset() : 0;
        t->wake = (uint64_t)ns > base ? ns - base : 0;
    } else
        t->wake = monotonic_ns() + ns;
    t->wall = wall;
    return 0;
}
