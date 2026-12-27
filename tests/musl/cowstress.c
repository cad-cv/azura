// Check page balance over repeated exits and measure live large-fork cost.
// main keeps a touched private mapping through each group of forks.
#define _GNU_SOURCE
#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile char *touch(size_t n)
{
    volatile char *p = mmap(NULL, n, 3, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    assert(p != MAP_FAILED);
    for (size_t i = 0; i < n; i += 4096) p[i] = 1;
    return p;
}

int main(void)
{
    volatile char *p = touch(8 << 20);
    long before = syscall(10000);
    for (int mode = 0; mode < 3; mode++) {
        for (int i = 0; i < 1000; i++) {
            pid_t pid = fork();
            if (!pid) {
                if (mode == 1) kill(getpid(), SIGKILL);
                if (mode == 2) {
                    execl("/bin/child", "sh", "-c", "true", (char *)0);
                    _exit(5);
                }
                _exit(0);
            }
            int s;
            assert(pid > 0 && waitpid(pid, &s, 0) == pid);
            assert(s == (mode == 1 ? SIGKILL : 0));
        }
        assert(syscall(10000) == before);
    }
    assert(!munmap((void *)p, 8 << 20));
    p = touch(300 << 20);
    before = syscall(10000);
    pid_t pid = fork();
    if (!pid) {
        p[0] = 2;
        _exit(before - syscall(10000) >= 1024 || p[0] != 2);
    }
    int s;
    assert(pid > 0 && waitpid(pid, &s, 0) == pid && !s);
    assert(p[0] == 1 && syscall(10000) == before);
    puts("cowstress ok");
}
