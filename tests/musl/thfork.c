// Run fork, vfork and exec from pthreads and fork while siblings spin.
// Exercise concurrent COW faults and kernel writes to a sibling stack.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static atomic_int stop, ready, copy, done;
static _Alignas(4096) atomic_ulong pages[4][512];
static struct timespec *dest;
static int gate[2], ack[2];

static void reap(pid_t p, int code)
{
    int status;
    assert(p > 0 && waitpid(p, &status, 0) == p && status == code*256);
}

static void *spin(void *p)
{
    long i = (long)p;
    pages[i][0] = 1; // main counts on it once all are ready
    ready++;
    while (!stop) {
        pages[i][0]++;
        if (!i && copy && !done) {
            assert(!syscall(SYS_clock_gettime, CLOCK_MONOTONIC, dest));
            done = 1;
        }
    }
    return NULL;
}

// Kill the lender while a vfork child still holds the original mm.
static _Alignas(16) char stack[16384];
static volatile int borrowed;

static int borrower(void *p)
{
    (void)p;
    borrowed = 1;
    char c;
    assert(read(gate[0], &c, 1) == 1 && borrowed == 1);
    return 29;
}

static void *lend(void *p)
{
    clone(borrower, stack + sizeof stack, CLONE_VM | CLONE_VFORK | SIGCHLD, p);
    abort();
}

static void loan(void)
{
    pid_t pid = fork();
    if (!pid) {
        pthread_t t;
        assert(!pthread_create(&t, NULL, lend, NULL));
        while (!borrowed) sched_yield();
        _exit(17);
    }
    reap(pid, 17);
    assert(write(gate[1], "v", 1) == 1);
    int s;
    assert(wait(&s) > 0 && s == 29*256);
}

static void *spawn(void *p)
{
    int pid = fork();
    if (!pid)
        _exit(syscall(SYS_gettid) != getpid() || syscall(10003) != 3);
    reap(pid, 0);
    pid = vfork();
    if (!pid) _exit(23);
    reap(pid, 23);
    return p;
}

static void *replace(void *p)
{
    (void)p;
    char id[32];
    snprintf(id, sizeof id, "%d", getpid());
    assert(syscall(SYS_gettid) != getpid());
    execl("/missing", "x", (char *)0);
    assert(errno == ENOENT && syscall(10003) == 3);
    execl("/bin/thfork", "replaced", id, (char *)0);
    abort();
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[0], "replaced")) {
        assert(getpid() == atoi(argv[1]) && getpid() == syscall(SYS_gettid));
        assert(syscall(10003) == 2);
        return 41;
    }
    pid_t pid = fork();
    pthread_t t[4];
    if (!pid) {
        assert(!pthread_create(t, NULL, replace, NULL));
        for (;;) pause();
    }
    reap(pid, 41);
    assert(!pthread_create(t, NULL, spawn, NULL));
    assert(!pthread_join(*t, NULL));
    _Alignas(4096) struct timespec area[256] = {0};
    dest = area + 100;
    assert(!pipe(gate) && !pipe(ack));
    loan();
    for (long i = 0; i < 4; i++) assert(!pthread_create(t+i, NULL, spin, (void *)i));
    while (ready < 4) sched_yield();
    pid = fork();
    if (!pid) {
        unsigned long v[4];
        for (int i = 0; i < 4; i++) v[i] = pages[i][0];
        assert(write(ack[1], "x", 1) == 1);
        char ch;
        assert(read(gate[0], &ch, 1) == 1);
        for (int i = 0; i < 4; i++) assert(v[i] == pages[i][0]);
        assert(!dest->tv_sec && !dest->tv_nsec);
        _exit(0);
    }
    char ch;
    assert(read(ack[0], &ch, 1) == 1);
    copy = 1;
    while (!done) sched_yield();
    assert(dest->tv_sec || dest->tv_nsec);
    assert(write(gate[1], "x", 1) == 1);
    reap(pid, 0);
    for (int n = 0; n < 200; n++) {
        pid = fork();
        if (!pid) {
            assert(syscall(10003) == 6 && getpid() == syscall(SYS_gettid));
            for (int i = 0; i < 4; i++) {
                assert(pages[i][0]);
                pages[i][0] = 0;
            }
            _exit(0);
        }
        reap(pid, 0);
        for (int i = 0; i < 4; i++) assert(pages[i][0]);
    }
    stop = 1;
    for (int i = 0; i < 4; i++) assert(!pthread_join(t[i], NULL));
    puts("thfork ok");
}
