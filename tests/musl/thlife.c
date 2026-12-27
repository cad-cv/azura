// Check leader-first exit, group exit and repeatable allocation costs.
// main observes the task table and page pool with ktest-only calls.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int fd[2];
static void *quit(void *p)
{
    long mode = (long)p;
    if (mode == 1) exit(37);
    if (mode) {
        char c;
        assert(read(fd[0], &c, 1) == 1);
        assert(write(fd[1], "x", 1) == 1);
        if (mode == 3) syscall(SYS_exit, 0);
    }
    return NULL;
}

static void cycle(void)
{
    pthread_t t;
    assert(!pthread_create(&t, NULL, quit, NULL));
    assert(!pthread_join(t, NULL));
}

int main(void)
{
    assert(!pipe(fd));
    for (long i = 1; i <= 3; i++) {
        pid_t p = fork();
        assert(p >= 0);
        if (!p) {
            pthread_t t;
            assert(!pthread_create(&t, NULL, quit, (void *)i));
            if (i == 1) pause();
            if (i == 2) pthread_exit(NULL);
            syscall(SYS_exit, 42);
            abort();
        }
        int s;
        if (i > 1) {
            usleep(50000);
            assert(!waitpid(p, &s, WNOHANG));
            assert(write(fd[1], "y", 1) == 1);
        }
        assert(waitpid(p, &s, 0) == p);
        assert(s == (i == 1 ? 37 : i == 2 ? 0 : 42)*256);
        if (i > 1) {
            char c;
            assert(read(fd[0], &c, 1) == 1 && c == 'x');
        }
    }
    cycle();
    long pages = syscall(10000), slots = syscall(10003);
    assert(slots == 1);
    for (int i = 0; i < 5000; i++) cycle();
    assert(slots == syscall(10003) && pages == syscall(10000));
    puts("thlife ok");
}
