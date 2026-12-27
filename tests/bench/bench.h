// Shared by callbench.c, ipcbench.c and scalebench.c. run times an operation
// in 21 batches of about 8 ms and prints the median, 10th and 90th percentile
// of the time per operation as one MICRO line. ONLY=name limits a run to one
// test, SPIN=seconds repeats it for the profiler in tests/linuxprofile.py.
#pragma once
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define BATCHES 21

static inline void check(int ok, const char *what)
{
    if (!ok) {
        printf("BENCHFAIL %s errno=%d\n", what, errno);
        fflush(stdout);
        _exit(1);
    }
}

static inline double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

static inline double batch(void (*f)(void), long n)
{
    double start = now();
    for (long i = 0; i < n; i++)
        f();
    return now() - start;
}

static inline int ascending(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

// One call of f does div operations.
static inline void run(const char *name, void (*f)(void), double div)
{
    const char *only = getenv("ONLY"), *spin = getenv("SPIN");
    if (only && strcmp(only, name))
        return;
    double t[BATCHES];
    long n = 1;
    batch(f, 2);
    while (n < 1 << 20 && batch(f, n) < 4000)
        n *= 2;
    if (spin) {
        printf("SPIN begin\n");
        fflush(stdout);
        for (double end = now() + atof(spin) * 1e6; now() < end;)
            batch(f, n);
        printf("SPIN end\n");
        fflush(stdout);
        return;
    }
    for (int i = 0; i < BATCHES; i++)
        t[i] = batch(f, n) / n / div;
    qsort(t, BATCHES, sizeof *t, ascending);
    printf("MICRO %s us=%.3f lo=%.3f hi=%.3f n=%ld\n", name, t[BATCHES / 2], t[2], t[BATCHES - 3], n);
    fflush(stdout);
}

static inline void reap(pid_t pid)
{
    int status = 0;
    check(pid > 0 && waitpid(pid, &status, 0) == pid && !status, "child");
}

// musl counts the cores this process may use, so ask before the first pin.
static inline int cores(void)
{
    static int n;
    return n ? n : (n = sysconf(_SC_NPROCESSORS_CONF));
}

// A negative number allows all cores again.
static inline void pin(int cpu)
{
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int i = 0; i < cores(); i++)
        if (cpu < 0 || cpu % cores() == i)
            CPU_SET(i, &set);
    check(!sched_setaffinity(0, sizeof set, &set), "affinity");
}
