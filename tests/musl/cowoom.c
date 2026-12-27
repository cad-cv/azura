// Overcommit and running out of memory: a mapping larger than RAM is refused,
// COW and first-touch faults end the largest or youngest process, in user
// stores and in system calls that already hold data for the caller.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define P 4096L
#define FLAGS (MAP_PRIVATE|MAP_ANONYMOUS)

static long limit(void) // user memory cannot take the last 256 pages
{
    return syscall(10000) - 256;
}

static void exercise(void)
{
    int s, fd[2];
    long base = syscall(10000), n = limit() * 5 / 8;
    assert(mmap(NULL, 1L << 32, 3, FLAGS, -1, 0) == MAP_FAILED && errno == ENOMEM);
    char *sparse = mmap(NULL, 1L << 32, 3, FLAGS | MAP_NORESERVE, -1, 0);
    assert(sparse != MAP_FAILED);
    sparse[1L << 31] = 1;
    assert(!munmap(sparse, 1L << 32));
    volatile char *p = mmap(NULL, n * P, 3, FLAGS, -1, 0);
    assert(p != MAP_FAILED && base - syscall(10000) < 16);
    for (long i = 0; i < n; i++)
        p[i * P] = 7;
    long left = syscall(10000);
    for (int mode = 0; mode < 3; mode++) {
        assert(!pipe(fd));
        pid_t pid = fork(); // needs page tables only
        assert(pid >= 0);
        if (!pid) {
            for (long i = 0; i < n; i++)
                if (mode == 0)
                    p[i * P] = 42;
                else if (mode == 1)
                    clock_gettime(CLOCK_MONOTONIC, (void *)(p + i * P));
                else {
                    char c = 'x';
                    if (write(fd[1], &c, 1) != 1 || read(fd[0], (char *)p + i * P, 1) != 1 || p[i * P] != 'x')
                        _exit(2);
                }
            _exit(1);
        }
        assert(waitpid(pid, &s, 0) == pid && WIFSIGNALED(s) && WTERMSIG(s) == SIGKILL);
        close(fd[0]);
        close(fd[1]);
        for (long i = 0; i < n; i++)
            assert(p[i * P] == 7);
        assert(syscall(10000) == left);
    }
    // A larger process than the one that asks is ended first.
    int hog[2];
    assert(!munmap((void *)p, n * P) && !pipe(hog));
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        char *q = mmap(NULL, n * P, 3, FLAGS | MAP_POPULATE, -1, 0);
        if (q == MAP_FAILED || write(hog[1], "!", 1) != 1)
            _exit(1);
        pause();
    }
    char c;
    assert(read(hog[0], &c, 1) == 1);
    p = mmap(NULL, n * P, 3, FLAGS, -1, 0);
    assert(p != MAP_FAILED);
    for (long i = 0; i < n; i++)
        p[i * P] = 1;
    assert(waitpid(pid, &s, 0) == pid && WIFSIGNALED(s) && WTERMSIG(s) == SIGKILL);
    assert(!munmap((void *)p, n * P) && !close(hog[0]) && !close(hog[1]));
}

int main(void)
{
    exercise();
    puts("cowoom ok");
}
