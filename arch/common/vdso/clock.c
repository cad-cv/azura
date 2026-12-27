// Runs in user space, in every program: clock_gettime, gettimeofday, time and
// getcpu without a system call. Clocks that need the scheduler, and anything
// unknown, still make one. musl and glibc find the functions by name.
#include <arch/cpu.h>
#include <arch/vdso.h>
#include <kernel/vdso.h>

#define SECOND 1000000000UL
struct timespec { long sec, nsec; };
extern const struct vdso_data vdso_data __attribute__((visibility("hidden"))); // from vdso.lds
#define EXPORT __attribute__((visibility("default")))

#define WALL (1u << 0 | 1u << 5 | 1u << 8 | 1u << 11)                // REALTIME, _COARSE, _ALARM, TAI
#define UPTIME (1u << 1 | 1u << 4 | 1u << 6 | 1u << 7 | 1u << 9)     // MONOTONIC, _RAW, _COARSE, BOOTTIME, _ALARM

static inline uint64_t wall(void)
{
    return __atomic_load_n(&vdso_data.wall, __ATOMIC_RELAXED);
}

EXPORT int VDSO_NAME(clock_gettime)(int clock, struct timespec *ts)
{
    unsigned bit = (unsigned)clock < 32 ? 1u << clock : 0;
    if (!(bit & (WALL | UPTIME)))
        return vdso_call(CALL_GETTIME, clock, (long)ts);
    uint64_t ns = scale_ticks(&vdso_data, counter_read()) + (bit & WALL ? wall() : 0);
    ts->sec = ns / SECOND;
    ts->nsec = ns % SECOND;
    return 0;
}

EXPORT int VDSO_NAME(gettimeofday)(struct timespec *tv, int *zone)
{
    if (tv) {
        uint64_t ns = scale_ticks(&vdso_data, counter_read()) + wall();
        tv->sec = ns / SECOND;
        tv->nsec = ns % SECOND / 1000;
    }
    if (zone)
        zone[0] = zone[1] = 0;
    return 0;
}

#ifdef __x86_64__
EXPORT long VDSO_NAME(time)(long *out)
{
    long now = (scale_ticks(&vdso_data, counter_read()) + wall()) / SECOND;
    if (out)
        *out = now;
    return now;
}

EXPORT int VDSO_NAME(getcpu)(unsigned *cpu, unsigned *node, void *unused)
{
    (void)unused;
    if (!vdso_data.rdtscp)
        return vdso_call(CALL_GETCPU, (long)cpu, (long)node);
    unsigned id;
    asm volatile("rdtscp" : "=c"(id) :: "eax", "edx");
    if (cpu)
        *cpu = id;
    if (node)
        *node = 0;
    return 0;
}
#endif
