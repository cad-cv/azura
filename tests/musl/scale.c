// Structures that grow with the number of tasks, waiters and pages: numbers of
// a PID namespace expire, futex waiters move between words without loss, and
// holes of memory files cost nothing.
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include "ns.h"
enum { FUTEX_WAIT, FUTEX_WAKE, FUTEX_REQUEUE = 3, FUTEX_PRIVATE_FLAG = 128 };
#ifndef FALLOC_FL_PUNCH_HOLE
enum { FALLOC_FL_KEEP_SIZE = 1, FALLOC_FL_PUNCH_HOLE = 2 };
#endif

static char stack[65536];
static int inside(void *arg)
{
    (void)arg;
    // The leader of a group ends, its number must outlive many others.
    int leader = fork();
    if (!leader) {
        setpgid(0, 0);
        if (!fork())
            for (;;)
                pause();
        _exit(0);
    }
    CHECK(leader == 2 && waitpid(leader, NULL, 0) == leader);
    for (int i = 0; i < 1000; i++) {
        int p = fork();
        if (!p)
            _exit(getpid() != i + 4);
        int status;
        CHECK(p == i + 4 && waitpid(p, &status, 0) == p && !status);
    }
    CHECK(kill(500, 0) == -1 && errno == ESRCH);
    CHECK(getpgid(3) == leader && !kill(-leader, 9) && wait(NULL) == 3);
    return 0;
}

#define WAITERS 20
static int from, to[2], order[WAITERS], turn, asleep;
static long futex(int *word, int op, int value, long more, int *other)
{
    return syscall(SYS_futex, word, op | FUTEX_PRIVATE_FLAG, value, more, other, 0);
}
static void *waiter(void *arg)
{
    __atomic_add_fetch(&asleep, 1, __ATOMIC_SEQ_CST);
    CHECK(!futex(&from, FUTEX_WAIT, 0, 0, NULL));
    order[__atomic_fetch_add(&turn, 1, __ATOMIC_SEQ_CST)] = (long)arg;
    return NULL;
}

int main(void)
{
    int status, child = clone(inside, stack + sizeof stack, CLONE_NEWPID | SIGCHLD, NULL);
    CHECK(child > 0 && waitpid(child, &status, 0) == child && !status);

    pthread_t threads[WAITERS];
    for (long i = 0; i < WAITERS; i++) {
        CHECK(!pthread_create(&threads[i], NULL, waiter, (void *)i));
        while (__atomic_load_n(&asleep, __ATOMIC_SEQ_CST) <= i)
            usleep(100);
    }
    usleep(100000); // on their way from the count into the wait
    CHECK(futex(&from, FUTEX_REQUEUE, 0, 15, &to[0]) == 15);
    CHECK(futex(&to[0], FUTEX_REQUEUE, 1, 4, &to[1]) == 5);
    CHECK(futex(&to[0], FUTEX_WAKE, 100, 0, NULL) == 10 && futex(&to[1], FUTEX_WAKE, 100, 0, NULL) == 4);
    CHECK(futex(&from, FUTEX_WAKE, 100, 0, NULL) == 5 && !futex(&to[0], FUTEX_WAKE, 100, 0, NULL));
    unsigned seen = 0;
    for (int i = 0; i < WAITERS; i++)
        CHECK(!pthread_join(threads[i], NULL));
    for (int i = 0; i < WAITERS; i++)
        seen |= 1u << order[i];
    CHECK(turn == WAITERS && seen == (1u << WAITERS) - 1);

    // 6 GiB with three pages of data take little more than those.
    int fd = memfd_create("holes", 0);
    long before = syscall(10000);
    const off_t far = 6L << 30;
    CHECK(fd >= 0 && !ftruncate(fd, far) && before - syscall(10000) < 16);
    CHECK(pwrite(fd, "a", 1, 5L << 30) == 1 && pwrite(fd, "b", 1, far - 1) == 1 && pwrite(fd, "c", 1, 7) == 1);
    CHECK(before - syscall(10000) < 24);
    char c = 1;
    CHECK(pread(fd, &c, 1, 3L << 30) == 1 && !c && pread(fd, &c, 1, 5L << 30) == 1 && c == 'a');
    char *p = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 2L << 30);
    CHECK(p != MAP_FAILED && !p[0]);
    p[4096] = 'd';
    CHECK(pread(fd, &c, 1, (2L << 30) + 4096) == 1 && c == 'd');
    CHECK(!fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 4096, far - 8192));
    CHECK(!p[4096] && pread(fd, &c, 1, 5L << 30) == 1 && !c && pread(fd, &c, 1, 7) == 1 && c == 'c');
    CHECK(pread(fd, &c, 1, far - 1) == 1 && c == 'b');
    CHECK(!munmap(p, 8192) && !ftruncate(fd, 8) && !ftruncate(fd, far) && pread(fd, &c, 1, far - 1) == 1 && !c);
    CHECK(!ftruncate(fd, 0) && !close(fd));
    puts("scale ok");
    return 0;
}
