// Swap on an ext4 file: swapon errors, single pages through every edit of a
// mapping, system calls with swapped buffers, fork, memory pressure, swapoff.
#include "swap.h"
#include <pthread.h>
#include <sys/uio.h>

#define SLOTS 40960u // 160 MiB
#define FILE "/mnt/swap"

static void errors(void)
{
    int fd = open("/mnt/bad", O_RDWR | O_CREAT, 0600);
    assert(fd >= 0 && !ftruncate(fd, 64 * PAGE));
    assert(!close(fd) && swapon("/mnt/bad", 0) == -1 && errno == EINVAL); // a hole
    fd = open("/mnt/bad", O_RDWR);
    make_swap(fd, 64);
    assert(pwrite(fd, "x", 1, 4090) == 1);
    close(fd);
    assert(swapon("/mnt/bad", 0) == -1 && errno == EINVAL); // damaged magic
    assert(!unlink("/mnt/bad"));
    assert(swapon("/mnt", 0) == -1 && errno == EINVAL);
    assert(swapon("/dev/vda", 0) == -1 && errno == EBUSY); // mounted
    assert(swapoff(FILE) == -1);
}

static void edits(void)
{
    char *p = map(64);
    fill(p, 64, 1);
    out(p, 64);
    assert(swapped() == 64 && value("/proc/swaps", "file") == (SLOTS - 1) * 4);
    unsigned char v[64];
    assert(!mincore(p, 64 * PAGE, v) && !(v[5] & 1));
    check(p, 64, 1);
    out(p, 64);
    assert(!madvise(p, 4 * PAGE, MADV_DONTNEED) && !p[0] && !p[3 * PAGE]);
    assert(!munmap(p + 4 * PAGE, 4 * PAGE));
    assert(!mprotect(p + 8 * PAGE, 8 * PAGE, PROT_NONE) && !mprotect(p + 8 * PAGE, 8 * PAGE, PROT_READ));
    for (int i = 8; i < 16; i++)
        assert(*(uint64_t *)(p + i * PAGE) == (i * 1000003ul ^ 1));
    char *q = mremap(p + 16 * PAGE, 16 * PAGE, 32 * PAGE, MREMAP_MAYMOVE);
    assert(q != MAP_FAILED && q != p + 16 * PAGE);
    for (int i = 0; i < 16; i++)
        assert(*(uint64_t *)(q + i * PAGE) == ((i + 16) * 1000003ul ^ 1));
    out(q, 16);
    assert(!mlock(q, 16 * PAGE) && !mincore(q, 16 * PAGE, v) && (v[0] & v[15] & 1));
    assert(madvise(q, PAGE, MADV_PAGEOUT) == -1 && errno == EINVAL);
    assert(!munmap(q, 32 * PAGE) && !munmap(p, 64 * PAGE) && !swapped());
}

static void calls(void)
{
    char *p = map(32), *q = map(32);
    int fds[2];
    assert(!pipe(fds));
    fill(p, 16, 2);
    fill(q, 16, 3);
    out(p, 16);
    out(q, 16);
    assert(write(fds[1], p, 16 * PAGE) == 16 * PAGE && read(fds[0], q, 16 * PAGE) == 16 * PAGE);
    check(q, 16, 2);
    int fd = open("/mnt/data", O_RDWR | O_CREAT, 0600);
    out(p, 16);
    assert(fd >= 0 && pwrite(fd, p, 16 * PAGE, 0) == 16 * PAGE);
    out(q, 16);
    assert(pread(fd, q, 16 * PAGE, 0) == 16 * PAGE);
    check(q, 16, 2);
    struct iovec iov[2] = {{q, 5000}, {q + 5000, 16 * PAGE - 5000}};
    fill(q, 16, 9);
    out(q, 16);
    assert(preadv(fd, iov, 2, 0) == 16 * PAGE);
    check(q, 16, 2);
    close(fd);
    close(fds[0]);
    close(fds[1]);
    assert(!unlink("/mnt/data") && !munmap(p, 32 * PAGE) && !munmap(q, 32 * PAGE));
}

static void forks(void)
{
    char *p = map(256);
    fill(p, 256, 4);
    out(p, 128); // half out before, half shared when they go
    int status, pid = fork();
    assert(pid >= 0);
    if (!pid) {
        check(p, 256, 4);
        fill(p, 200, 5);
        out(p, 256);
        check(p, 200, 5);
        _exit(0);
    }
    out(p, 256);
    check(p, 256, 4);
    fill(p, 100, 6);
    out(p, 256);
    assert(waitpid(pid, &status, 0) == pid && !status);
    check(p, 100, 6);
    for (int i = 100; i < 256; i++)
        assert(*(uint64_t *)(p + i * PAGE) == (i * 1000003ul ^ 4));
    assert(!munmap(p, 256 * PAGE));
}

// 2 MiB blocks leave page by page.
static void blocks(void)
{
    char *p = map(2048);
    assert(!madvise(p, 2048 * PAGE, MADV_HUGEPAGE));
    fill(p, 2048, 8);
    assert(value("/proc/self/smaps_rollup", "AnonHugePages"));
    out(p, 2048);
    assert(swapped() == 2048 && !value("/proc/self/smaps_rollup", "AnonHugePages"));
    check(p, 2048, 8);
    assert(!munmap(p, 2048 * PAGE));
}

static char *shared;
static size_t count;
static void *worker(void *arg)
{
    size_t me = (size_t)arg;
    for (int round = 0; round < 3; round++)
        for (size_t i = me; i < count; i += 4) {
            uint64_t *w = (uint64_t *)(shared + i * PAGE);
            assert(w[me] == (round ? i + round - 1 : 0));
            w[me] = i + round;
        }
    return NULL;
}

// Leave 32 MiB, then use 96 in four threads and in a child.
static void pressure(void)
{
    size_t rest = available() - 8192;
    char *lock = map(rest);
    assert(!mlock(lock, rest * PAGE));
    count = 24576;
    shared = map(count);
    pthread_t t[4];
    for (size_t i = 0; i < 4; i++)
        assert(!pthread_create(&t[i], NULL, worker, (void *)i));
    for (int i = 0; i < 4; i++)
        assert(!pthread_join(t[i], NULL));
    int status, pid = fork();
    assert(pid >= 0);
    for (size_t i = 0; i < count; i++) {
        uint64_t *w = (uint64_t *)(shared + i * PAGE);
        assert(w[i % 4] == i + 2);
        if (i % 7 == 0)
            w[8] = !pid;
    }
    if (!pid)
        _exit(0);
    assert(waitpid(pid, &status, 0) == pid && !status);
    for (size_t i = 0; i < count; i += 7)
        assert(!*(uint64_t *)(shared + i * PAGE + 64));
    assert(swapped() > 8192 && value("/proc/vmstat", "pswpin") > 8192);
    assert(!munmap(lock, rest * PAGE));
    assert(!swapoff(FILE) && !swapped());
    for (size_t i = 0; i < count; i++)
        assert(((uint64_t *)(shared + i * PAGE))[i % 4] == i + 2);
    assert(!munmap(shared, count * PAGE));
}

int main(void)
{
    assert(!mkdir("/mnt", 0755) || errno == EEXIST);
    assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    errors();
    int fd = open(FILE, O_RDWR | O_CREAT, 0600);
    assert(fd >= 0);
    make_swap(fd, SLOTS);
    assert(swapon(FILE, 0) == -1 && errno == ETXTBSY && !close(fd));
    for (int round = 0; round < 2; round++) {
        assert(!swapon(FILE, 0) && swapon(FILE, 0) == -1 && errno == EBUSY);
        assert(open(FILE, O_RDWR) == -1 && errno == ETXTBSY && truncate(FILE, 0) == -1 && errno == ETXTBSY);
        assert(value("/proc/meminfo", "SwapTotal") == (SLOTS - 1) * 4);
        assert(umount("/mnt") == -1 && errno == EBUSY);
        edits();
        calls();
        forks();
        blocks();
        sync();
        assert(value("/proc/meminfo", "SwapFree") == (SLOTS - 1) * 4);
        if (round)
            pressure();
        else
            assert(!swapoff(FILE));
        assert(value("/proc/meminfo", "SwapTotal") == 0);
    }
    assert(!unlink(FILE) && !umount("/mnt") && !rmdir("/mnt"));
    puts("ext4_swap ok");
    return 0;
}
