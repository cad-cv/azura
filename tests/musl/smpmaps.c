// The lists of regions of one inode: many processes map, split, join, fork and
// drop the same files under a share, while others need all lists right:
// F_SEAL_WRITE (EBUSY while a writable shared mapping exists), truncation
// (SIGBUS behind the end, no stale page), last references of unlinked files.
#include "smp.h"
#include <setjmp.h>
#include <sys/stat.h>
#define PAGE 4096UL
#define N 32
static sigjmp_buf back;
static void bus(int s) { (void)s; siglongjmp(back, 1); }

static void mapper(int fd, int id)
{
    unsigned seed = id;
    for (int round = 0; round < 400; round++) {
        char *p = mmap(NULL, N * PAGE, PROT_READ, MAP_SHARED, fd, 0);
        assert(p != MAP_FAILED);
        int cut = 1 + rand_r(&seed) % (N - 2);
        assert(!mprotect(p + cut * PAGE, PAGE, PROT_NONE));
        assert(!mprotect(p + cut * PAGE, PAGE, PROT_READ));
        for (int i = 0; i < N; i++)
            assert(p[i * PAGE] == (char)i);
        assert(!madvise(p, N * PAGE, MADV_DONTNEED) && !munmap(p + cut * PAGE, PAGE));
        assert(p[0] == 0 && !munmap(p, N * PAGE));
        // An unlinked file whose last user is a mapping that a sharer drops.
        char name[40];
        snprintf(name, sizeof name, "/smp_maps.%d", id);
        int own = open(name, O_CREAT | O_RDWR, 0600);
        assert(own >= 0 && !ftruncate(own, 4 * PAGE) && pwrite(own, "abc", 3, 0) == 3);
        p = mmap(NULL, 4 * PAGE, 3, MAP_SHARED, own, 0);
        assert(p != MAP_FAILED && !close(own) && !unlink(name) && !memcmp(p, "abc", 3));
        assert(!munmap(p, 4 * PAGE));
    }
}

static void cutter(int id)
{
    char name[40];
    snprintf(name, sizeof name, "/smp_cut.%d", id);
    int fd = open(name, O_CREAT | O_RDWR, 0600);
    assert(fd >= 0);
    signal(SIGBUS, bus);
    for (int round = 0; round < 300; round++) {
        assert(!ftruncate(fd, 4 * PAGE) && pwrite(fd, "xyz", 3, 2 * PAGE) == 3);
        char *p = mmap(NULL, 4 * PAGE, 3, MAP_SHARED, fd, 0);
        assert(p != MAP_FAILED && p[2 * PAGE] == 'x');
        assert(!ftruncate(fd, PAGE));
        if (!sigsetjmp(back, 1)) {
            (void)*(volatile char *)(p + 2 * PAGE);
            assert(!"a page behind the end");
        }
        assert(!munmap(p, 4 * PAGE));
    }
    assert(!close(fd) && !unlink(name));
}

int main(void)
{
    printf("cpus=%d\n", cpus());
    fflush(stdout);
    int n = 2 * cpus(), status, fd = open("/smp_maps", O_CREAT | O_TRUNC | O_RDWR, 0600);
    pid_t pid[64];
    assert(fd >= 0);
    for (int i = 0; i < N; i++)
        assert(pwrite(fd, &(char){i}, 1, i * PAGE) == 1);
    long before = 0;
    for (int pass = 0; pass < 3; pass++) {
        for (int i = 0; i < n; i++) {
            assert((pid[i] = fork()) >= 0);
            if (!pid[i]) {
                i % 4 == 3 ? cutter(i) : mapper(fd, i + 1);
                _exit(0);
            }
        }
        for (int i = 0; i < n; i++)
            assert(waitpid(pid[i], &status, 0) == pid[i] && !status);
        if (!pass)
            before = pages();
    }
    long gone = before - pages();
    printf("page drift=%ld\n", gone);
    assert(gone < 64 && !close(fd) && !unlink("/smp_maps"));
    puts("smpmaps ok");
    return 0;
}
