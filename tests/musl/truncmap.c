// Tests invalidation across fork, regrowth and private copies.
// Catch SIGBUS locally to inspect the exact fault code and address.
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#define P 4096

static sigjmp_buf retry;
static volatile char *expected;

static void fault(int sig, siginfo_t *i, void *ctx)
{
    (void)ctx;
    assert(sig == SIGBUS && i->si_code == BUS_ADRERR && i->si_addr == expected);
    siglongjmp(retry, 1);
}

static void bus(volatile char *p)
{
    expected = p;
    if (!sigsetjmp(retry, 1)) {
        (void)*p;
        assert(0);
    }
}

static void exercise(void)
{
    const char *path = "/tmp/truncmap";
    int fd = open(path, O_CREAT | O_RDWR, 0600);
    assert(fd >= 0 && !ftruncate(fd, 3 * P));
    char *a = mmap(NULL, 3 * P, 3, MAP_SHARED, fd, 0);
    char *b = mmap(NULL, 3 * P, 3, MAP_PRIVATE, fd, 0);
    assert(a != MAP_FAILED && b != MAP_FAILED);
    a[0] = 4;
    a[P] = 5;
    a[2 * P] = 6;
    b[P] = 7;
    int gate[2];
    assert(!pipe(gate));
    pid_t child = fork();
    if (!child) {
        char *c = mmap(NULL, 2 * P, 3, MAP_SHARED, fd, P);
        assert(c != MAP_FAILED && !ftruncate(fd, P + 1));
        assert(a[0] == 4 && c[0] == 5 && !c[1]);
        bus(c + P + 11);
        bus(a + 2 * P);
        assert(write(gate[1], "!", 1) == 1);
        _exit(0);
    }
    char byte;
    assert(child > 0 && read(gate[0], &byte, 1) == 1);
    bus(a + 2 * P + 12);
    bus(b + 2 * P);
    assert(a[0] == 4 && a[P] == 5 && b[P] == 7);
    int status;
    assert(waitpid(child, &status, 0) == child && !status);
    assert(!close(gate[0]) && !close(gate[1]));
    a[P + 1] = 9;
    assert(!ftruncate(fd, P + 2) && a[P + 1] == 0);
    assert(!truncate(path, 0));
    bus(a);
    bus(b);
    assert(b[P] == 7);
    child = fork();
    if (!child) {
        bus(a + P);
        _exit(0);
    }
    assert(child > 0 && waitpid(child, &status, 0) == child && !status);
    assert(!mprotect(a + P, P, 1) && !ftruncate(fd, 3 * P));
    assert(!a[0] && !a[P] && !a[2 * P] && !b[0] && b[P] == 7);
    a[0] = 3;
    assert(b[0] == 3);
    int other = open(path, O_WRONLY | O_TRUNC);
    assert(other >= 0 && !close(other));
    bus(a);
    bus(b + 2 * P);
    assert(b[P] == 7);
    assert(!close(fd) && !unlink(path));
    assert(!munmap(a, 3 * P) && !munmap(b, 3 * P));
}

int main(void)
{
    struct sigaction sa = {.sa_sigaction = fault, .sa_flags = SA_SIGINFO};
    assert(!sigaction(SIGBUS, &sa, NULL));
    exercise(); // the first round touches stack and library pages for good
    long before = syscall(10000);
    exercise();
    assert(syscall(10000) == before);
    puts("truncmap ok");
}
