// Measure one touched-heap fork and a sequential BusyBox ash exec loop.
// Samples live child cost separately from post-wait page balance.
#define _GNU_SOURCE
#include <stdlib.h>
#include <stdio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static long micros(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

int main(void)
{
    volatile char *p = malloc(16 << 20);
    if (!p) return 1;
    for (int i = 0; i < (16 << 20); i += 4096) p[i] = 1;
    int fd[2], s;
    if (pipe(fd)) return 2;
    long base = syscall(10000), start = micros();
    pid_t child = fork();
    if (!child) {
        long live = syscall(10000);
        _exit(write(fd[1], &live, sizeof live) != sizeof live);
    }
    if (child < 0 || waitpid(child, &s, 0) != child || s) return 3;
    long elapsed = micros() - start, live;
    if (read(fd[0], &live, sizeof live) != sizeof live) return 4;
    long delta = syscall(10000) - base;
    live -= base;
    free((void *)p);
    base = syscall(10000);
    start = micros();
    child = fork();
    if (!child) {
        execl("/bin/busybox", "ash", "-c",
              "i=0; while [ $i -lt 100 ]; do /bin/true || exit 1; i=$((i+1)); done",
              (char *)0);
        _exit(2);
    }
    if (child < 0 || waitpid(child, &s, 0) != child || s) return 5;
    long ash = micros() - start, balance = syscall(10000) - base;
    if (balance || delta) return 6;
    printf("bench fork=%ldus live=%ld net=%ld ash=%ldus net=%ld\n",
           elapsed, live, delta, ash, balance);
    puts("bench ok");
}
