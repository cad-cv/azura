// Demand paging: lazy anonymous and file pages, COW after fork, stack growth,
// protection splits, mremap, madvise, mincore and mlock.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE 4096UL
#define RW (PROT_READ | PROT_WRITE)
#define ANON (MAP_PRIVATE | MAP_ANONYMOUS)

static long available(void) { return syscall(10000); }

static char *map(size_t pages, int prot, int flags, int fd)
{
    char *p = mmap(NULL, pages * PAGE, prot, flags, fd, 0);
    assert(p != MAP_FAILED);
    return p;
}

// Run f(p) in a child and return the signal that ended it, or -status.
static int child(void (*f)(char *), char *p)
{
    int status, pid = fork();
    assert(pid >= 0);
    if (!pid) {
        f(p);
        _exit(0);
    }
    assert(waitpid(pid, &status, 0) == pid);
    return WIFSIGNALED(status) ? WTERMSIG(status) : -WEXITSTATUS(status);
}

static void load(char *p) { (void)*(volatile char *)p; }
static void store(char *p) { *(volatile char *)p = 1; }

static unsigned present(char *p, size_t pages)
{
    unsigned char v[64];
    unsigned n = 0;
    assert(pages <= sizeof v && !mincore(p, pages * PAGE, v));
    for (size_t i = 0; i < pages; i++)
        n += v[i] & 1;
    return n;
}

static void lazy(void)
{
    long before = available();
    char *p = map(1 << 15, RW, ANON, -1); // 128 MiB
    assert(before - available() < 16);
    for (size_t i = 0; i < 1 << 15; i += 1 << 10)
        assert(!p[i * PAGE]);
    assert(before - available() < 64); // the zero page and tables only
    for (size_t i = 0; i < 1 << 15; i += 1 << 10)
        p[i * PAGE + 7] = (char)(i >> 10) + 1;
    long used = before - available();
    assert(used >= 32 && used < 96);
    for (size_t i = 0; i < 1 << 15; i += 1 << 10)
        assert(p[i * PAGE + 7] == (char)(i >> 10) + 1 && !p[i * PAGE + 6]);
    assert(!munmap(p, (1UL << 15) * PAGE) && available() == before);
}

static void copies(void)
{
    char *p = map(16, RW, ANON, -1), *s = map(16, RW, MAP_SHARED | MAP_ANONYMOUS, -1);
    memset(p, 'p', 8 * PAGE);
    int pid = fork(), status;
    assert(pid >= 0);
    if (!pid) {
        for (int i = 0; i < 16; i++) {
            assert(p[i * PAGE] == (i < 8 ? 'p' : 0));
            p[i * PAGE] = 'c';
            s[i * PAGE] = (char)i; // never touched before the fork
        }
        _exit(0);
    }
    assert(waitpid(pid, &status, 0) == pid && !status);
    for (int i = 0; i < 16; i++)
        assert(p[i * PAGE] == (i < 8 ? 'p' : 0) && s[i * PAGE] == i);
    assert(!munmap(p, 16 * PAGE) && !munmap(s, 16 * PAGE));
}

static void files(void)
{
    char page[PAGE];
    int fd = open("/demand", O_RDWR | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0);
    for (int i = 0; i < 8; i++) {
        memset(page, 'a' + i, PAGE);
        assert(write(fd, page, PAGE) == PAGE);
    }
    char *s = map(10, RW, MAP_SHARED, fd), *p = map(10, RW, MAP_PRIVATE, fd);
    // Untouched private pages still follow the file.
    assert(pwrite(fd, "z", 1, PAGE) == 1 && p[PAGE] == 'z' && s[PAGE] == 'z');
    p[2 * PAGE] = '!';
    s[3 * PAGE] = '?';
    assert(pread(fd, page, 1, 2 * PAGE) == 1 && page[0] == 'c');
    assert(pread(fd, page, 1, 3 * PAGE) == 1 && page[0] == '?' && p[3 * PAGE] == '?');
    // A hole reads as zero through one mapping and is filled by the other.
    assert(!ftruncate(fd, 10 * PAGE) && !s[8 * PAGE] && !p[8 * PAGE]);
    s[8 * PAGE] = 'h';
    assert(p[8 * PAGE] == 'h' && pread(fd, page, 1, 8 * PAGE) == 1 && page[0] == 'h');
    assert(!ftruncate(fd, 4 * PAGE));
    assert(child(load, s + 5 * PAGE) == SIGBUS && child(store, p + 6 * PAGE) == SIGBUS);
    // The same for the kernel: EFAULT, and no signal.
    int pipes[2];
    assert(!pipe(pipes) && write(pipes[1], s + 5 * PAGE, 1) == -1 && errno == EFAULT);
    assert(!ftruncate(fd, 10 * PAGE) && !s[5 * PAGE] && !s[8 * PAGE] && p[2 * PAGE] == '!');
    close(pipes[0]);
    close(pipes[1]);
    int ro = open("/demand", O_RDONLY);
    assert(ro >= 0 && mmap(NULL, PAGE, RW, MAP_SHARED, ro, 0) == MAP_FAILED && errno == EACCES);
    char *r = map(1, PROT_READ, MAP_SHARED, ro);
    assert(mprotect(r, PAGE, RW) == -1 && errno == EACCES && child(store, r) == SIGSEGV);
    assert(!munmap(r, PAGE) && !munmap(s, 10 * PAGE) && !munmap(p, 10 * PAGE));
    assert(!close(ro) && !close(fd) && !unlink("/demand"));
}

static __attribute__((noinline)) int depth(int n)
{
    volatile char block[2048];
    asm volatile("" ::"r"(block) : "memory");
    block[0] = (char)n;
    int below = n ? depth(n - 1) : 0;
    return below + block[0] - (char)n;
}

static void deep(char *p)
{
    struct rlimit l = {8 << 20, 8 << 20};
    assert(!setrlimit(RLIMIT_STACK, &l));
    _exit(depth((int)(uintptr_t)p) ? 1 : 0);
}

static void limited(char *p)
{
    struct rlimit l = {1 << 20, 1 << 20};
    assert(!setrlimit(RLIMIT_STACK, &l));
    _exit(depth((int)(uintptr_t)p) ? 1 : 0);
}

static void stacks(void)
{
    assert(child(deep, (char *)3000) == 0); // about 6 of 8 MiB
    assert(child(deep, (char *)8000) == SIGSEGV);
    assert(child(limited, (char *)300) == 0 && child(limited, (char *)1000) == SIGSEGV);
}

static void splits(void)
{
    char *p = map(9, RW, ANON, -1);
    memset(p, 'm', 4 * PAGE);
    assert(!mprotect(p + 3 * PAGE, 3 * PAGE, PROT_READ));
    assert(p[3 * PAGE] == 'm' && !p[4 * PAGE]);
    assert(child(store, p + 3 * PAGE) == SIGSEGV && child(store, p + 5 * PAGE) == SIGSEGV);
    store(p + 2 * PAGE);
    store(p + 6 * PAGE);
    assert(!mprotect(p + 4 * PAGE, PAGE, PROT_NONE) && child(load, p + 4 * PAGE) == SIGSEGV);
    assert(!mprotect(p, 9 * PAGE, RW) && p[3 * PAGE] == 'm');
    for (int i = 0; i < 9; i++)
        store(p + i * PAGE);
    assert(!munmap(p + 4 * PAGE, PAGE) && child(load, p + 4 * PAGE) == SIGSEGV);
    assert(mprotect(p, 9 * PAGE, RW) == -1 && errno == ENOMEM);
    assert(!munmap(p, 9 * PAGE));
}

static void moves(void)
{
    char *p = map(8, RW, ANON, -1);
    for (int i = 0; i < 4; i++)
        p[i * PAGE] = (char)('0' + i);
    assert(!munmap(p + 4 * PAGE, 4 * PAGE));
    char *q = mremap(p, 4 * PAGE, 6 * PAGE, 0);
    assert(q == p && !q[5 * PAGE]);
    map(1, RW, ANON, -1);
    char *wall = mmap(p + 6 * PAGE, PAGE, RW, ANON | MAP_FIXED, -1, 0);
    assert(wall == p + 6 * PAGE);
    assert(mremap(p, 6 * PAGE, 12 * PAGE, 0) == MAP_FAILED && errno == ENOMEM);
    q = mremap(p, 6 * PAGE, 12 * PAGE, MREMAP_MAYMOVE);
    assert(q != MAP_FAILED && q != p && child(load, p) == SIGSEGV);
    for (int i = 0; i < 12; i++)
        assert(q[i * PAGE] == (i < 4 ? '0' + i : 0));
    char *to = map(20, PROT_NONE, ANON, -1);
    p = mremap(q, 12 * PAGE, 3 * PAGE, MREMAP_MAYMOVE | MREMAP_FIXED, to + 4 * PAGE);
    assert(p == to + 4 * PAGE && p[2 * PAGE] == '2' && child(load, q) == SIGSEGV);
    assert(child(load, to + 3 * PAGE) == SIGSEGV && child(load, to + 7 * PAGE) == SIGSEGV);
    assert(mremap(p, 2 * PAGE, PAGE, MREMAP_FIXED, to) == MAP_FAILED && errno == EINVAL);
    assert(mremap(p, 2 * PAGE, 2 * PAGE, MREMAP_MAYMOVE | MREMAP_FIXED, p + PAGE) == MAP_FAILED && errno == EINVAL);
    assert(mremap(p, 3 * PAGE, PAGE, 0) == p && child(load, p + PAGE) == SIGSEGV);
    assert(!munmap(to, 20 * PAGE) && !munmap(wall, PAGE));
}

static void advice(void)
{
    // The kernel may fill a mapping at once if the last one like it was used.
    for (unsigned i = 0; i < 40; i++) {
        size_t n = 1 + i / 20 * 11;
        char *q = map(n, RW, ANON, -1);
        for (size_t at = 0; at < n * PAGE; at += 512)
            assert(!q[at]);
        memset(q, 'y', n * PAGE);
        assert(!munmap(q, n * PAGE));
    }
    char *p = map(16, RW, ANON, -1);
    assert(!madvise(p, 16 * PAGE, MADV_DONTNEED) && !present(p, 16));
    memset(p, 'x', 8 * PAGE);
    assert(present(p, 8) == 8 && present(p, 16) < 16); // a few pages ahead are fine
    assert(!madvise(p, 4 * PAGE, MADV_DONTNEED) && !present(p, 4) && present(p + 4 * PAGE, 4) == 4 && !p[0] && p[4 * PAGE] == 'x');
    assert(!madvise(p + 8 * PAGE, 4 * PAGE, 23) && present(p + 8 * PAGE, 4) == 4); // POPULATE_WRITE
    assert(madvise(p + 1, PAGE, MADV_DONTNEED) == -1 && errno == EINVAL);
    assert(madvise(p, PAGE, 9999) == -1 && errno == EINVAL);
    assert(!madvise(p + 4 * PAGE, PAGE, MADV_WIPEONFORK) && !madvise(p + 5 * PAGE, PAGE, MADV_DONTFORK));
    int pid = fork(), status;
    assert(pid >= 0);
    if (!pid) {
        assert(!p[4 * PAGE] && p[6 * PAGE] == 'x');
        load(p + 5 * PAGE);
        _exit(0);
    }
    assert(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
    assert(p[4 * PAGE] == 'x' && p[5 * PAGE] == 'x');
    assert(!mlock(p + 12 * PAGE, 2 * PAGE + 1) && present(p + 12 * PAGE, 3) == 3);
    assert(madvise(p + 12 * PAGE, PAGE, MADV_DONTNEED) == -1 && errno == EINVAL);
    assert(!munlock(p, 16 * PAGE) && !madvise(p + 12 * PAGE, PAGE, MADV_DONTNEED));
    assert(!munmap(p + 9 * PAGE, PAGE) && madvise(p, 16 * PAGE, MADV_DONTNEED) == -1 && errno == ENOMEM);
    assert(!present(p, 9) && !present(p + 10 * PAGE, 6)); // applied around the hole
    unsigned char v[16];
    assert(mincore(p, 16 * PAGE, v) == -1 && errno == ENOMEM);
    assert(mlock(p, 16 * PAGE) == -1 && errno == ENOMEM && !munlock(p, 9 * PAGE));
    assert(!munmap(p, 16 * PAGE));
    p = map(8, RW, ANON | MAP_POPULATE, -1);
    assert(present(p, 8) == 8 && !munmap(p, 8 * PAGE));
    assert(!mlockall(MCL_FUTURE));
    p = map(8, RW, ANON, -1);
    assert(present(p, 8) == 8 && !munlockall() && !munmap(p, 8 * PAGE));
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    for (int round = 0; round < 2; round++) {
        lazy();
        copies();
        files();
        stacks();
        splits();
        moves();
        advice();
    }
    puts("demand ok");
    return 0;
}
