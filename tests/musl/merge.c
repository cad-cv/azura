// Adjacent anonymous mappings merge internally. Partial unmap, mremap and
// mprotect must still act on the exact range, across fork and page recovery.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef PR_SET_VMA
#define PR_SET_VMA 0x53564d41
#define PR_SET_VMA_ANON_NAME 0
#endif
#define PAGE 4096L
#define COUNT 2000
static const int flags = MAP_PRIVATE | MAP_ANONYMOUS;

// Allocating here would map a buffer into the holes under test.
static int lines(void)
{
    static char text[4096];
    int fd = open("/proc/self/maps", O_RDONLY), n = 0;
    assert(fd >= 0);
    for (ssize_t got; (got = read(fd, text, sizeof text));) {
        assert(got > 0);
        for (ssize_t i = 0; i < got; i++)
            n += text[i] == '\n';
    }
    assert(!close(fd));
    return n;
}

static void body(void)
{
    char *base = mmap(NULL, COUNT * PAGE, PROT_NONE, flags, -1, 0);
    assert(base != MAP_FAILED);
    int before = lines();
    // Fill in an interleaved order so ranges join on the left, right and both.
    for (int step = 0; step < 2; step++)
        for (int i = step; i < COUNT; i += 2) {
            char *p = base + i * PAGE;
            assert(mmap(p, PAGE, 3, flags | MAP_FIXED, -1, 0) == p);
            *(int *)p = i;
        }
    int filled = lines();
    assert(filled <= before);
    // A hole and a permission change stay visible.
    assert(!munmap(base + 100 * PAGE, PAGE));
    assert(!mprotect(base + 200 * PAGE, PAGE, PROT_READ));
    assert(lines() == filled + 3);
    assert(!mprotect(base + 200 * PAGE, PAGE, 3));
    assert(lines() == filled + 1);
    // Shrink, refuse to grow over a neighbor, then move, all inside one range.
    char *p = base + 300 * PAGE;
    assert(mremap(p, 4 * PAGE, 2 * PAGE, 0) == p);
    assert(mremap(p, 2 * PAGE, 4 * PAGE, 0) == p && !p[2 * PAGE]);
    assert(mremap(p, 4 * PAGE, 5 * PAGE, 0) == MAP_FAILED && errno == ENOMEM);
    char *q = mremap(p, 2 * PAGE, 8 * PAGE, MREMAP_MAYMOVE);
    assert(q != MAP_FAILED && q != p && ((int *)q)[0] == 300 && *(int *)(q + PAGE) == 301);
    assert(mremap(base + 99 * PAGE, 2 * PAGE, PAGE, 0) == MAP_FAILED && errno == EFAULT);
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        for (int i = 0; i < COUNT; i++)
            if (i != 100 && (i < 300 || i > 303))
                assert(*(int *)(base + i * PAGE) == i);
        assert(!munmap(base, 50 * PAGE));
        _exit(0);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid && !status);
    assert(*(int *)(base + 10 * PAGE) == 10);
    assert(!munmap(base, COUNT * PAGE) && !munmap(q, 8 * PAGE));
}

// Is there exactly one line in maps from here to there, with this name?
static int named(char *at, size_t size, const char *name)
{
    static char text[65536];
    char want[64];
    snprintf(want, sizeof want, "%08lx-%08lx ", (long)at, (long)at + size);
    int fd = open("/proc/self/maps", O_RDONLY);
    size_t have = 0;
    assert(fd >= 0);
    for (ssize_t got; (got = read(fd, text + have, sizeof text - 1 - have)) > 0;)
        have += got;
    close(fd);
    text[have] = 0;
    char *line = strstr(text, want);
    if (!line)
        return 0;
    *strchr(line, '\n') = 0;
    return name ? strstr(line, name) != NULL : !strchr(line, '[');
}

static int label(char *at, size_t size, const char *name)
{
    return prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, at, size, name);
}

// PR_SET_VMA splits, joins and survives fork and mremap.
static void names(void)
{
    char *p = mmap(NULL, 16 * PAGE, 3, flags, -1, 0), *hole = p + 16 * PAGE;
    assert(p != MAP_FAILED && !munmap(hole - PAGE, PAGE));
    assert(!label(p + 4 * PAGE, 3 * PAGE + 1, "JS heap") && named(p + 4 * PAGE, 4 * PAGE, "[anon:JS heap]"));
    assert(!label(p + 8 * PAGE, 2 * PAGE, "JS heap") && named(p + 4 * PAGE, 6 * PAGE, "[anon:JS heap]"));
    char *q = mremap(p + 4 * PAGE, PAGE, 2 * PAGE, MREMAP_MAYMOVE);
    assert(q != MAP_FAILED && named(q, 2 * PAGE, "[anon:JS heap]") && !munmap(q, 2 * PAGE));
    int status, pid = fork();
    if (!pid)
        _exit(!named(p + 5 * PAGE, 5 * PAGE, "[anon:JS heap]"));
    assert(waitpid(pid, &status, 0) == pid && !status);
    assert(!label(p + 5 * PAGE, 5 * PAGE, NULL));
    assert(named(p + 5 * PAGE, 10 * PAGE, NULL) && !label(p, 0, "x"));
    assert(label(p + 1, PAGE, "x") == -1 && errno == EINVAL);
    assert(label(p, PAGE, "a[b") == -1 && errno == EINVAL);
    char big[81];
    memset(big, 'n', 80);
    big[80] = 0;
    assert(label(p, PAGE, big) == -1 && errno == EINVAL);
    big[79] = 0;
    assert(!label(p, PAGE, big) && named(p, PAGE, big));
    assert(label(p, PAGE, (char *)8) == -1 && errno == EFAULT);
    assert(label(p + 14 * PAGE, 2 * PAGE, "end") == -1 && errno == ENOMEM && named(p + 14 * PAGE, PAGE, "[anon:end]"));
    int fd = open("/tmp/named", O_RDWR | O_CREAT, 0600);
    assert(fd >= 0 && !ftruncate(fd, PAGE));
    char *f = mmap(NULL, PAGE, 3, MAP_PRIVATE, fd, 0);
    assert(f != MAP_FAILED && label(f, PAGE, "x") == -1 && errno == EBADF && !munmap(f, PAGE));
    assert(!close(fd) && !unlink("/tmp/named") && !munmap(p, 15 * PAGE));
}

int main(void)
{
    names();
    body(); // settle stdio and page tables
    long free = syscall(10000);
    body();
    assert(syscall(10000) == free);
    puts("merge ok");
    return 0;
}
