// Exercise private leaves in both write orders, across three generations,
// and through read-only transitions. Also checks tmpfs aliases.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE 4096
#define ANON (MAP_ANONYMOUS | MAP_PRIVATE)
static volatile int bss, data = 1;
static _Thread_local volatile int tls = 2;

static void reap(pid_t pid)
{
    int s;
    assert(pid > 0 && waitpid(pid, &s, 0) == pid && !s);
}

static void isolation(int parent_first, volatile int *heap, volatile int *anon)
{
    volatile int stack;
    volatile int *pages[] = {heap, anon, &stack, &data, &bss, &tls};
    int fd[2], ack[2];
    assert(!pipe(fd) && !pipe(ack));
    for (int i = 0; i < 6; i++) *pages[i] = 13;
    pid_t pid = fork();
    assert(pid >= 0);
    char token;
    if (!pid) {
        if (parent_first) assert(read(fd[0], &token, 1) == 1);
        for (int i = 0; i < 6; i++) {
            assert(*pages[i] == 13);
            *pages[i] = 17;
        }
        if (!parent_first) assert(write(ack[1], "x", 1) == 1);
        if (!parent_first) assert(read(fd[0], &token, 1) == 1);
        for (int i = 0; i < 6; i++) assert(*pages[i] == 17);
        _exit(0);
    }
    if (!parent_first) assert(read(ack[0], &token, 1) == 1);
    for (int i = 0; i < 6; i++) {
        assert(*pages[i] == 13);
        *pages[i] = 19;
    }
    assert(write(fd[1], "y", 1) == 1);
    reap(pid);
    for (int i = 0; i < 6; i++) assert(*pages[i] == 19);
    close(fd[0]);
    close(fd[1]);
    close(ack[0]);
    close(ack[1]);
}

static void denied(int sig, siginfo_t *info, void *ctx)
{
    (void)ctx;
    _exit(sig != SIGSEGV || info->si_code != SEGV_ACCERR);
}

static void permissions(void *p)
{
    struct sigaction a = {.sa_sigaction=denied, .sa_flags=SA_SIGINFO};
    assert(!sigaction(SIGSEGV, &a, NULL));
    for (int i = 0; i < 4; i++) {
        assert(!mprotect(p, PAGE, (i == 0 || i == 3) ? PROT_READ : 3));
        pid_t pid = fork();
        if (!pid) {
            if (i) assert(!mprotect(p, PAGE, PROT_READ));
            if (i >= 2) assert(!mprotect(p, PAGE, PROT_WRITE));
            *(volatile int *)p = 42;
            _exit(i < 2);
        }
        reap(pid);
        assert(*(volatile int *)p == 19);
    }
    assert(!mprotect(p, PAGE, 3));
    assert(signal(SIGSEGV, SIG_DFL) != SIG_ERR);
}

static void mappings(void)
{
    int fd = open("/tmp/file", O_RDWR|O_CREAT, 0600);
    assert(fd >= 0 && write(fd, "a", 1) == 1);
    char *file = mmap(NULL, PAGE, 3, MAP_PRIVATE, fd, 0);
    char *shared = mmap(NULL, PAGE, 3, MAP_SHARED, fd, 0);
    char *anon = mmap(NULL, PAGE, 3, MAP_SHARED|MAP_ANONYMOUS, -1, 0);
    assert(file != MAP_FAILED && shared != MAP_FAILED && anon != MAP_FAILED);
    pid_t pid = fork();
    if (!pid) {
        assert(*file == 'a');
        *file = 'b';
        assert(*shared == 'a' && *file == 'b');
        *anon = 11;
        _exit(0);
    }
    reap(pid);
    char c;
    assert(*anon == 11 && *file == 'a' && pread(fd, &c, 1, 0) == 1 && c == 'a');
    *file = 'c';
    pid = fork();
    if (!pid) {
        *shared = 'd';
        _exit(0);
    }
    reap(pid);
    assert(*file == 'c' && *shared == 'd' && pread(fd, &c, 1, 0) == 1 && c == 'd');
    int ro = open("/tmp/file", O_RDONLY);
    assert(ro >= 0);
    void *alias = mmap(NULL, PAGE, PROT_READ, MAP_SHARED, ro, 0);
    assert(alias != MAP_FAILED);
    assert(mprotect(alias, PAGE, 3) == -1 && errno == EACCES);
    assert(!munmap(alias, PAGE) && !close(ro));
    assert(!close(fd) && !unlink("/tmp/file") && *shared == 'd');
}

int main(void)
{
    long b = syscall(SYS_brk, 0);
    assert(b > 0 && syscall(SYS_brk, b + PAGE) == b + PAGE);
    int *p = mmap(NULL, PAGE, 3, ANON, -1, 0);
    assert(p != MAP_FAILED);
    isolation(0, (void *)b, p);
    isolation(1, (void *)b, p);
    permissions(p);
    long before = syscall(10000);
    pid_t pid = fork();
    if (!pid) {
        pid_t sub = fork();
        if (!sub) {
            assert(*p == 19);
            *p = 21;
            assert(*(volatile int *)p == 21);
            _exit(0);
        }
        reap(sub);
        assert(*p == 19);
        *(volatile int *)p = 20;
        _exit(0);
    }
    reap(pid);
    assert(*p == 19 && syscall(10000) == before);
    *(volatile int *)p = 22;
    assert(syscall(10000) == before);
    mappings();
    puts("cow ok");
}
