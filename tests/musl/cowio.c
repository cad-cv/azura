// Force kernel writes into distinct untouched private pages after fork.
// Checks the parent buffers, including a signal stack, byte for byte.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define P 4096
static volatile sig_atomic_t delivered;
static char *alt;
static void handler(int sig)
{
    char local;
    delivered = sig == SIGUSR1 && (uintptr_t)&local - (uintptr_t)alt < 4*P;
}

int main(void)
{
    char *buf = mmap(NULL, 10*P, 3, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    assert(buf != MAP_FAILED);
    memset(buf, 0x55, 10*P);
    alt = buf + 6*P;
    stack_t stack = {.ss_sp=alt, .ss_size=4*P};
    struct sigaction a = {.sa_handler=handler, .sa_flags=SA_ONSTACK};
    assert(!sigaltstack(&stack, NULL) && !sigaction(SIGUSR1, &a, NULL));
    int fd = open("/tmp/r", O_RDWR|O_CREAT, 0600), pair[2];
    int dir = open("/tmp", O_RDONLY|O_DIRECTORY);
    assert(fd >= 0 && dir >= 0 && !pipe(pair));
    assert(write(fd, "xy", 2) == 2 && !lseek(fd, 0, SEEK_SET));
    assert(write(pair[1], "z", 1) == 1);
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        assert(read(fd, buf+P-1, 2) == 2 && !memcmp(buf+P-1, "xy", 2));
        assert(read(pair[0], buf+2*P, 1) == 1 && buf[2*P] == 'z');
        assert(syscall(SYS_getdents64, dir, buf+3*P, P) > 0 && buf[3*P+18] != 0x55);
        pid_t child = fork();
        if (!child) _exit(7);
        int *s = (void *)(buf+4*P);
        assert(child > 0 && waitpid(child, s, 0) == child && *s == 7*256);
        struct timespec *ts = (void *)(buf+5*P);
        assert(!clock_gettime(CLOCK_MONOTONIC, ts) && ts->tv_nsec < 1000000000);
        assert(!raise(SIGUSR1) && delivered);
        assert(!mprotect(buf, P, PROT_READ));
        assert(syscall(SYS_clock_gettime, CLOCK_MONOTONIC, buf) == -1 && errno == EFAULT);
        _exit(0);
    }
    int s;
    assert(waitpid(pid, &s, 0) == pid && !s && !delivered);
    for (int i = 0; i < 10*P; i++) assert(buf[i] == 0x55);
    assert(!unlink("/tmp/r"));
    puts("cowio ok");
}
