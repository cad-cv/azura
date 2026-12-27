// Exercise foreground group stops and SIGCONT interruption of a futex.
// Run under interactive shells or a headless parent that drives the job.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int word;
static atomic_int tid, resumed;
static sigset_t set;

static void handler(int sig)
{
    assert(sig == SIGCONT && syscall(SYS_gettid) == tid);
    resumed = 1;
}

static void *worker(void *p)
{
    assert(!pthread_sigmask(SIG_UNBLOCK, &set, NULL));
    tid = syscall(SYS_gettid);
    assert(syscall(SYS_futex, &word, 128, 0, NULL) == -1 && errno == EINTR);
    assert(resumed);
    puts("thread resumed");
    if (p) for (;;) pause();
    return p;
}

static void job(int fd)
{
    struct sigaction a = {.sa_handler=handler};
    assert(!sigaction(SIGCONT, &a, NULL));
    sigemptyset(&set);
    sigaddset(&set, SIGCONT);
    assert(!pthread_sigmask(SIG_BLOCK, &set, NULL));
    pthread_t t;
    assert(!pthread_create(&t, NULL, worker, fd < 0 ? &t : NULL));
    if (fd >= 0) {
        while (!tid || !syscall(10001, tid)) usleep(1000);
        assert(write(fd, "x", 1) == 1);
    } else {
        while (!tid) usleep(1000);
        puts("thread ready");
    }
    assert(!pthread_join(t, NULL));
    if (fd >= 0) _exit(0);
    for (;;) pause();
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "foreground")) job(-1);
    int fd[2], s;
    assert(!pipe(fd));
    int p = fork();
    assert(p >= 0);
    if (!p) job(fd[1]);
    char ch;
    assert(read(fd[0], &ch, 1) == 1);
    assert(!kill(p, SIGTSTP));
    assert(waitpid(p, &s, WUNTRACED) == p && WIFSTOPPED(s) && WSTOPSIG(s) == SIGTSTP);
    assert(!kill(p, SIGCONT));
    assert(waitpid(p, &s, 0) == p && s == 0);
    puts("thjob ok");
}
