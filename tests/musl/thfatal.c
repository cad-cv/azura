// Kill a group with siblings in five different blocking syscalls.
// The parent checks status, wait queue teardown, slots and page balance.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int fd[2], word;
static atomic_int tid[5];
static void *worker(void *p)
{
    long i = (long)p;
    tid[i] = syscall(SYS_gettid);
    char ch;
    struct pollfd poller = {fd[0], POLLIN, 0};
    switch (i) {
    case 0: syscall(SYS_futex, &word, 128, 0, NULL); break;
    case 1: read(fd[0], &ch, 1); break;
    case 2: sleep(100); break;
    case 4: read(0, &ch, 1); break;
    case 3: ppoll(&poller, 1, NULL, NULL); break;
    }
    _exit(80+i);
}

static void check(int sig)
{
    pid_t p = fork();
    assert(p >= 0);
    if (!p) {
        pthread_t t[5];
        for (long i = 0; i < 5; i++) assert(!pthread_create(t+i, NULL, worker, (void *)i));
        for (int i = 0; i < 5; i++)
            while (!tid[i] || !syscall(10004, tid[i])) sched_yield();
        assert(!kill(getpid(), sig));
        _exit(99);
    }
    int s;
    assert(waitpid(p, &s, 0) == p && WIFSIGNALED(s) && WTERMSIG(s) == sig);
    assert(waitpid(-1, &s, WNOHANG) == -1 && errno == ECHILD);
    assert(syscall(10003) == 1);
}

int main(void)
{
    assert(!pipe(fd));
    long base = syscall(10000);
    check(SIGTERM);
    check(SIGKILL);
    assert(syscall(10000) == base);
    puts("thfatal ok");
}
