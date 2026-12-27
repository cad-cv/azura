// Shared helpers for the smp* programs: CPU count, pinning and deadlines.
// Every program must also pass on one CPU, where spins yield to the tick.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static inline int cpus(void)
{
    cpu_set_t set;
    assert(!sched_getaffinity(0, sizeof set, &set));
    return CPU_COUNT(&set);
}

static inline void pin(int cpu)
{
    unsigned long mask = 1ul << cpu;
    assert(!syscall(SYS_sched_setaffinity, 0, sizeof mask, &mask));
}

static inline double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static inline long pages(void) { return syscall(10000); }

static inline pthread_t start(void *(*fn)(void *), long arg)
{
    pthread_t t;
    assert(!pthread_create(&t, NULL, fn, (void *)arg));
    return t;
}

static inline void join(pthread_t t) { assert(!pthread_join(t, NULL)); }
