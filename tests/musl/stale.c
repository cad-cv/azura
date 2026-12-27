// The TLB survives system calls, so every mapping change must drop exactly
// what it replaced. Sizes straddle the switch from page to full flushes.
#include <assert.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE 4096
static sigjmp_buf env;

static void fault(int sig)
{
    siglongjmp(env, sig);
}

static int faults(volatile char *p, int write)
{
    int sig = sigsetjmp(env, 1);
    if (!sig) {
        if (write)
            *p = 1;
        else
            (void)*p;
    }
    return sig;
}

static void touch(char *p, int pages, char v)
{
    for (int i = 0; i < pages; i++)
        p[i * PAGE] = v + i;
}

static void expect(char *p, int pages, char v)
{
    for (int i = 0; i < pages; i++)
        assert(((volatile char *)p)[i * PAGE] == (char)(v + i));
}

static void rounds(int pages)
{
    size_t len = pages * PAGE;
    int rw = PROT_READ | PROT_WRITE, anon = MAP_PRIVATE | MAP_ANONYMOUS;
    char *p = mmap(0, len, rw, anon, -1, 0), *guard = mmap(0, PAGE, rw, anon, -1, 0);
    assert(p != MAP_FAILED && guard != MAP_FAILED);
    *guard = 77;
    for (int round = 0; round < 20; round++) {
        touch(p, pages, round);
        // Replacement must expose zeroes, not the old frames.
        assert(mmap(p, len, rw, anon | MAP_FIXED, -1, 0) == p);
        for (int i = 0; i < pages; i++)
            assert(!((volatile char *)p)[i * PAGE]);
        touch(p, pages, round + 1);
        assert(!mprotect(p, len, PROT_READ));
        assert(faults(p, 1) == SIGSEGV && faults(p + len - PAGE, 1) == SIGSEGV);
        expect(p, pages, round + 1);
        assert(!mprotect(p, len, PROT_NONE));
        assert(faults(p, 0) == SIGSEGV && faults(p + len - PAGE, 0) == SIGSEGV);
        assert(!mprotect(p, len, rw));
        expect(p, pages, round + 1);

        // Parent and child must both split off after fork.
        pid_t pid = fork();
        if (!pid) {
            touch(p, pages, 100);
            expect(p, pages, 100);
            _exit(0);
        }
        touch(p, pages, round + 2);
        int status;
        assert(pid > 0 && waitpid(pid, &status, 0) == pid && !status);
        expect(p, pages, round + 2);

        assert(!munmap(p, len));
        assert(faults(p, 0) == SIGSEGV && faults(p + len - PAGE, 0) == SIGSEGV);
        assert(mmap(p, len, rw, anon | MAP_FIXED, -1, 0) == p);
        assert(!p[0] && !p[len - PAGE] && *guard == 77);
    }
    assert(!munmap(p, len) && !munmap(guard, PAGE));
}

int main(void)
{
    struct sigaction sa = {.sa_handler = fault};
    assert(!sigaction(SIGSEGV, &sa, 0));
    rounds(1);
    rounds(31);
    rounds(32);
    rounds(33);
    rounds(600); // crosses a leaf table
    puts("stale ok");
    return 0;
}
