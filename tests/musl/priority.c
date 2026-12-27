// Nice values, policies and their effect on the share of one CPU, shown in
// /proc/self/stat and inherited by children.
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("priority line %d errno %d\n", __LINE__, errno); return 1; } } while (0)
struct attr { unsigned size, policy; unsigned long flags; int nice; unsigned priority; unsigned long times[3]; };

static int fields(int *priority, int *nice, int *rt, int *policy)
{
    char buf[1024] = {0};
    FILE *f = fopen("/proc/self/stat", "r");
    fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    char *p = strrchr(buf, ')') + 2;
    int i = 3;
    for (p = strtok(p, " "); p; p = strtok(NULL, " "), i++)
        *(i == 18 ? priority : i == 19 ? nice : i == 40 ? rt : i == 41 ? policy : &(int){0}) = atoi(p);
    return i;
}

// CPU time in ms that two children get out of the same period on one CPU.
static void race(int nice_b, int policy_b, int rt_b, long out[2])
{
    int fd[2];
    pipe(fd);
    pid_t pid[2];
    cpu_set_t one;
    // One window for both. A starved child must not start its own later.
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    CPU_ZERO(&one);
    CPU_SET(0, &one);
    for (int i = 0; i < 2; i++)
        if (!(pid[i] = fork())) {
            sched_setaffinity(0, sizeof one, &one);
            struct timespec now, cpu;
            // Wait at normal priority until both exist, then apply the policy.
            usleep(100000);
            if (i) {
                setpriority(PRIO_PROCESS, 0, nice_b);
                if (policy_b)
                    syscall(SYS_sched_setscheduler, 0, policy_b, &rt_b);
            }
            do {
                for (volatile int j = 0; j < 1000; j++) {}
                clock_gettime(CLOCK_MONOTONIC, &now);
            } while ((now.tv_sec - start.tv_sec) * 1000 + (now.tv_nsec - start.tv_nsec) / 1000000 < 1600);
            clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cpu);
            long r[2] = {i, cpu.tv_sec * 1000 + cpu.tv_nsec / 1000000};
            write(fd[1], r, sizeof r);
            _exit(0);
        }
    for (int i = 0; i < 2; i++) {
        long r[2];
        read(fd[0], r, sizeof r);
        out[r[0]] = r[1];
    }
    while (wait(NULL) > 0) {}
    close(fd[0]);
    close(fd[1]);
}

int main(void)
{
    int pr = -1, ni = -1, rt = -1, po = -1, zero = 0, ten = 10, value;
    CHECK(getpriority(PRIO_PROCESS, 0) == 0 && syscall(SYS_getpriority, 0, 0) == 20);
    CHECK(fields(&pr, &ni, &rt, &po) == 53 && pr == 20 && ni == 0 && rt == 0 && po == 0);
    CHECK(syscall(SYS_getpriority, 3, 0) < 0 && errno == EINVAL);
    CHECK(syscall(SYS_getpriority, 0, 999999) < 0 && errno == ESRCH);
    CHECK(!setpriority(PRIO_PROCESS, 0, -5) && fields(&pr, &ni, &rt, &po) == 53 && pr == 15 && ni == -5);
    CHECK(!setpriority(PRIO_PROCESS, 0, 100) && getpriority(PRIO_PROCESS, 0) == 19);
    pid_t pid = fork();
    int status;
    if (!pid) { // inherited, and an ordinary user can only be nicer
        if (getpriority(PRIO_PROCESS, 0) != 19 || setpriority(PRIO_PROCESS, 0, 5) || setuid(1000))
            _exit(1);
        if (!setpriority(PRIO_PROCESS, 0, 4) || errno != EACCES || setpriority(PRIO_PROCESS, 0, 6))
            _exit(2);
        if (!setpriority(PRIO_PROCESS, getppid(), 19) || errno != EPERM)
            _exit(3);
        value = 1;
        if (!syscall(SYS_sched_setscheduler, 0, SCHED_RR, &value) || errno != EPERM)
            _exit(4);
        _exit(0);
    }
    CHECK(waitpid(pid, &status, 0) == pid && !status);
    CHECK(!setpriority(PRIO_PROCESS, 0, 0) && !setpriority(PRIO_PGRP, 0, 3) && getpriority(PRIO_USER, 0) <= 3);
    CHECK(!setpriority(PRIO_PGRP, 0, 0));

    CHECK(syscall(SYS_sched_get_priority_max, SCHED_FIFO) == 99 && syscall(SYS_sched_get_priority_min, SCHED_RR) == 1);
    CHECK(!syscall(SYS_sched_get_priority_max, SCHED_OTHER) && syscall(SYS_sched_get_priority_max, 9) < 0);
    CHECK(syscall(SYS_sched_getscheduler, 0) == SCHED_OTHER);
    CHECK(syscall(SYS_sched_setscheduler, 0, SCHED_BATCH, &ten) < 0 && errno == EINVAL);
    CHECK(!syscall(SYS_sched_setscheduler, 0, SCHED_BATCH, &zero) && syscall(SYS_sched_getscheduler, 0) == SCHED_BATCH);
    CHECK(syscall(SYS_sched_setscheduler, 0, 7, &zero) < 0 && errno == EINVAL);
    CHECK(!syscall(SYS_sched_setscheduler, 0, SCHED_RR | 0x40000000, &ten));
    CHECK(!syscall(SYS_sched_getparam, 0, &value) && value == 10 && fields(&pr, &ni, &rt, &po) == 53 && pr == -11 && rt == 10 && po == 2);
    struct timespec slice;
    CHECK(!syscall(SYS_sched_rr_get_interval, 0, &slice) && slice.tv_nsec == 10000000);
    pid = fork();
    if (!pid)
        _exit(syscall(SYS_sched_getscheduler, 0));
    CHECK(waitpid(pid, &status, 0) == pid && !status);
    struct attr a = {.size = sizeof a, .policy = SCHED_OTHER, .nice = 7}, b = {0};
    CHECK(!syscall(SYS_sched_setattr, 0, &a, 0) && !syscall(SYS_sched_getattr, 0, &b, sizeof b, 0));
    CHECK(b.size == sizeof b && !b.policy && b.nice == 7 && getpriority(PRIO_PROCESS, 0) == 7);
    CHECK(!setpriority(PRIO_PROCESS, 0, 0));

    long t[2];
    race(0, 0, 0, t);
    printf("equal %ld %ld\n", t[0], t[1]);
    CHECK(t[0] > 400 && t[1] > 400);
    race(10, 0, 0, t); // weights 1024 and 110
    printf("nice 10: %ld %ld\n", t[0], t[1]);
    CHECK(t[0] > 4 * t[1] && t[1] > 20);
    race(0, SCHED_IDLE, 0, t);
    printf("idle: %ld %ld\n", t[0], t[1]);
    CHECK(t[0] > 10 * t[1]);
    race(0, SCHED_FIFO, 5, t);
    printf("fifo: %ld %ld\n", t[0], t[1]);
    CHECK(t[1] > 900 && 4 * t[0] < t[1]);
    puts("priority ok");
    return 0;
}
