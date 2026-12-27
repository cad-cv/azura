// 2 MiB blocks: when they appear, and that every partial edit, fork and system
// call sees the same bytes as with single pages. No page may be lost.
#include "swap.h"
#include <pthread.h>
#include <sys/stat.h>

#define HUGE (2UL << 20)
#define PAGES 512UL
#define MODE "/sys/kernel/mm/transparent_hugepage/enabled"

static long blocks(void) { return value("/proc/self/smaps_rollup", "AnonHugePages") / 2048; }

// n aligned blocks with a page to spare on either side.
static char *area(size_t n, int advice)
{
    char *p = map((n + 2) * PAGES), *q = (char *)(((uintptr_t)p + HUGE) & ~(HUGE - 1));
    if (q > p)
        assert(!munmap(p, q - p));
    assert(!munmap(q + n * HUGE, p + (n + 2) * HUGE - (q + n * HUGE)));
    assert(!advice || !madvise(q, n * HUGE, advice));
    return q;
}

static int reap(int pid)
{
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    return status;
}

static void choice(void)
{
    char *p = area(4, 0);
    p[5] = 1;
    p[HUGE + 5 * PAGE] = 1;
    assert(!blocks()); // a sparse mapping stays small
    fill(p, 4 * PAGES, 1);
    assert(blocks() == 2); // the first two have single pages already
    check(p, 4 * PAGES, 1);
    assert(!munmap(p, 4 * HUGE));
    p = area(2, MADV_HUGEPAGE);
    p[HUGE - 1] = 1;
    assert(blocks() == 1 && !p[0] && !p[HUGE] && blocks() == 2 && p[HUGE - 1] == 1);
    assert(!munmap(p, 2 * HUGE));
    p = area(3, MADV_NOHUGEPAGE);
    fill(p, 3 * PAGES, 2);
    assert(!blocks() && !munmap(p, 3 * HUGE));
}

static void edits(void)
{
    char *p = area(4, MADV_HUGEPAGE);
    fill(p, 4 * PAGES, 3);
    assert(blocks() == 4);
    assert(!munmap(p + HUGE + 10 * PAGE, 5 * PAGE) && blocks() == 3);
    assert(!mprotect(p + 2 * HUGE + PAGE, PAGE, PROT_READ) && blocks() == 2);
    assert(!mprotect(p, HUGE, PROT_READ) && blocks() == 2 && !mprotect(p, HUGE, RW));
    assert(!madvise(p + 3 * HUGE, HUGE / 2, MADV_DONTNEED) && blocks() == 1 && !p[3 * HUGE]);
    for (size_t i = 0; i < 4 * PAGES; i++) {
        if ((i >= PAGES + 10 && i < PAGES + 15) || (i >= 3 * PAGES && i < 3 * PAGES + PAGES / 2))
            continue;
        assert(*(uint64_t *)(p + i * PAGE + 512) == ((i * 1000003 + 512) ^ 3));
    }
    assert(!madvise(p, HUGE, MADV_DONTNEED) && !p[7] && blocks() == 1); // and a new one
    int fd = open("/huge", O_RDWR | O_CREAT, 0600);
    fill(p, PAGES, 4);
    assert(fd >= 0 && pwrite(fd, p + 100, HUGE - 200, 0) == (long)HUGE - 200);
    memset(p, 0, HUGE);
    assert(pread(fd, p + 100, HUGE - 200, 0) == (long)HUGE - 200 && blocks() == 1);
    assert(!close(fd) && !unlink("/huge"));
    for (size_t j = 512; j < HUGE - 512; j += 512)
        assert(*(uint64_t *)(p + j) == ((j / PAGE * 1000003 + j % PAGE) ^ 4));
    assert(!munmap(p, 4 * HUGE) && !blocks());
}

static void moves(void)
{
    char *p = area(3, MADV_HUGEPAGE), *to = area(4, 0);
    fill(p, 3 * PAGES, 5);
    assert(mremap(p, 3 * HUGE, 3 * HUGE, MREMAP_MAYMOVE | MREMAP_FIXED, to) == to && blocks() == 3);
    check(to, 3 * PAGES, 5);
    p = mremap(to, 3 * HUGE, 3 * HUGE, MREMAP_MAYMOVE | MREMAP_FIXED, to + 3 * HUGE + 4 * HUGE + PAGE);
    assert(p == to + 7 * HUGE + PAGE && !blocks());
    check(p, 3 * PAGES, 5);
    assert(!munmap(p, 3 * HUGE) && !munmap(to, 4 * HUGE));
}

static void forks(void)
{
    char *p = area(3, MADV_HUGEPAGE);
    fill(p, 3 * PAGES, 6);
    for (int round = 0; round < 3; round++) {
        int go[2], pid;
        assert(!pipe(go) && (pid = fork()) >= 0);
        if (!pid) {
            char c;
            assert(blocks() == (round == 2 ? 2 : 3));
            check(p, 3 * PAGES, 6);
            p[HUGE + 9] = 'c';
            assert(!munmap(p + 2 * HUGE + PAGE, 3 * PAGE) && !close(go[1]) && !read(go[0], &c, 1));
            assert(p[HUGE + 9] == 'c' && *(uint64_t *)(p + HUGE + PAGE) == (513 * 1000003ul ^ 6));
            _exit(0);
        }
        if (round == 1) {
            *(volatile char *)(p + 3) = p[3]; // splits this one
            assert(blocks() == 2);
        }
        close(go[0]);
        close(go[1]);
        assert(!reap(pid));
        check(p, 3 * PAGES, 6);
        fill(p, 3 * PAGES, 6); // alone again
        assert(blocks() == (round ? 2 : 3));
    }
    assert(!munmap(p, 3 * HUGE));
}

static char *shared;
static volatile int stop;
static void *writer(void *arg)
{
    size_t me = (size_t)arg;
    for (uint64_t n = 1; !stop; n++)
        for (size_t i = me * 8; i < 2 * HUGE; i += 8 * PAGE) {
            *(volatile uint64_t *)(shared + i) = n;
            assert(*(volatile uint64_t *)(shared + i) == n);
        }
    return NULL;
}

// Blocks split and come back while others store to them.
static void races(void)
{
    shared = area(2, MADV_HUGEPAGE);
    stop = 0;
    pthread_t t[3];
    for (size_t i = 0; i < 3; i++)
        assert(!pthread_create(&t[i], NULL, writer, (void *)i));
    for (int i = 0; i < 100; i++) {
        size_t at = (size_t)(i % 7) * 32 * PAGE + 2 * PAGE; // the writers skip these pages
        shared[at] = (char)i;
        int pid = i % 10 ? 0 : fork();
        assert(pid >= 0);
        if (!pid && !(i % 10))
            _exit(shared[at] != (char)i);
        assert(!pid || !reap(pid));
        assert(!mprotect(shared + at, PAGE, PROT_READ) && shared[at] == (char)i);
        assert(!mprotect(shared + at, PAGE, RW) && !madvise(shared + at, PAGE, MADV_DONTNEED) && !shared[at]);
    }
    stop = 1;
    for (int i = 0; i < 3; i++)
        assert(!pthread_join(t[i], NULL));
    assert(!munmap(shared, 2 * HUGE));
}

static void modes(void)
{
    assert(!mkdir("/s", 0755) && !mount("sysfs", "/s", "sysfs", 0, NULL));
    char path[96], text[64] = "";
    snprintf(path, sizeof path, "/s%s", &MODE[4]);
    int fd = open(path, O_RDWR);
    assert(fd >= 0 && write(fd, "never\n", 6) == 6 && write(fd, "maybe", 5) == -1 && errno == EINVAL);
    assert(pread(fd, text, sizeof text, 0) > 0 && strstr(text, "[never]"));
    char *p = area(2, MADV_HUGEPAGE);
    fill(p, 2 * PAGES, 7);
    assert(!blocks() && write(fd, "always", 6) == 6 && !close(fd));
    assert(!munmap(p, 2 * HUGE) && !umount("/s") && !rmdir("/s"));
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    races(); // the stacks of the threads stay cached
    long before = available();
    for (int round = 0; round < 2; round++) {
        choice();
        edits();
        moves();
        forks();
    }
    long lost = before - available();
    assert(lost < 8);
    races();
    modes();
    puts("huge ok");
    return 0;
}
