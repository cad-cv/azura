// Exercise leader exit, group exit and non-leader exec with live waits.
// Each fork checks the surviving image, queue cleanup and page balance.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

enum { THREAD = 31, GROUP, EXEC };
static int fd[2][2], word;
static atomic_int tid[3];
static pthread_t sleepers[3];

static void *block(void *arg)
{
    long i = (long)arg;
    struct pollfd p = {fd[1][0], POLLIN, 0};
    char byte;
    tid[i] = syscall(SYS_gettid);
    if (!i)
        assert(read(fd[0][0], &byte, 1) == 1 && byte == 'r');
    else if (i == 1) {
        assert(ppoll(&p, 1, NULL, NULL) == 1 && p.revents == POLLIN);
        assert(read(fd[1][0], &byte, 1) == 1 && byte == 'p');
    } else
        assert(!syscall(SYS_futex, &word, 128, 0, NULL));
    return arg;
}

static void queued(void)
{
    for (int i = 0; i < 3; i++)
        while (!tid[i] || syscall(10001, tid[i]) != 1)
            sched_yield();
}

static void *change(void *arg)
{
    long mode = (long)arg;
    int pid = getpid();
    assert(syscall(SYS_gettid) != pid);
    if (mode == THREAD) {
        // The leader exits only after all three siblings have blocked.
        while (!syscall(SYS_tgkill, pid, pid, 0))
            sched_yield();
        assert(errno == ESRCH);
        queued();
        assert(write(fd[0][1], "r", 1) == 1);
        assert(write(fd[1][1], "p", 1) == 1);
        assert(syscall(SYS_futex, &word, 129, 1) == 1);
        for (long i = 0; i < 3; i++) {
            void *result;
            assert(!pthread_join(sleepers[i], &result) && result == (void *)i);
        }
        syscall(SYS_exit, 0); // last thread preserves the leader's status
    } else {
        queued();
        if (mode == GROUP)
            syscall(SYS_exit_group, GROUP);
        execl("/missing", "missing", (char *)NULL);
        assert(errno == ENOENT);
        queued();
        execl("/bin/thmmexit", "replaced", (char *)NULL);
    }
    _exit(99);
}

static void cycle(long mode)
{
    int pid = fork();
    assert(pid >= 0);
    if (!pid) {
        for (long i = mode != THREAD; i < 3; i++)
            assert(!pthread_create(sleepers+i, NULL, block, (void *)i));
        pthread_t controller;
        assert(!pthread_create(&controller, NULL, change, (void *)mode));
        if (mode == THREAD) {
            queued();
            syscall(SYS_exit, THREAD);
        } else
            block(NULL); // exec or exit_group retires the blocked leader
        _exit(98);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid && status == mode * 256);
    assert(syscall(10003) == 1);
}

int main(int argc, char **argv)
{
    if (argc == 1 && !strcmp(argv[0], "replaced")) {
        assert(getpid() == syscall(SYS_gettid) && syscall(10003) == 2);
        return EXEC;
    }
    assert(!pipe(fd[0]) && !pipe(fd[1]));
    long pages = syscall(10000);
    for (int i = 0; i < 1000; i++) {
        cycle(THREAD);
        cycle(GROUP);
        cycle(EXEC);
        assert(syscall(10000) == pages);
    }
    puts("thmmexit ok");
}
