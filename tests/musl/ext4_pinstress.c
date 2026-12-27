// Program text can pin nearly the whole block cache (32 MiB in the test
// kernel). Mapping cached pages must stay fast then, private mappings must
// still work past the limit, and every CPU keeps going under that load.
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE 4096ul
#define CACHE 8192ul // CACHE_SLOTS with CONFIG_KTEST
#define PAGES 10240ul // 40 MiB file
#define PART 4096ul
static int fd;

static double now(void)
{
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC, &t));
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void *map(size_t page, size_t count, int prot, int flags)
{
    return mmap(NULL, count * PAGE, prot, flags, fd, page * PAGE);
}

static void verify(const void *p, size_t page, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        const size_t *word = (const void *)((const char *)p + i * PAGE);
        assert(word[0] == page + i && word[511] == ~(page + i));
    }
}

// Best of three, so that a busy host does not fail the comparison.
static double remap(void)
{
    double best = 1e9;
    for (int i = 0; i < 3; i++) {
        double start = now();
        void *p = map(0, PART, PROT_READ, MAP_PRIVATE);
        double took = now() - start;
        assert(p != MAP_FAILED);
        verify(p, 0, PART);
        assert(!munmap(p, PART * PAGE));
        if (took < best)
            best = took;
    }
    return best;
}

static void worker(unsigned id)
{
    unsigned seed = id * 7919 + 1;
    static size_t block[512];
    for (int round = 0; round < 60; round++) {
        seed = seed * 1103515245 + 12345;
        size_t count = 1 + (seed >> 8) % 512, page = (seed >> 4) % (PAGES - count);
        size_t *p = map(page, count, PROT_READ | PROT_WRITE, MAP_PRIVATE);
        assert(p != MAP_FAILED);
        verify(p, page, count);
        *p = id; // must stay private
        assert(pread(fd, block, PAGE, page * PAGE) == PAGE && block[0] == page);
        assert(*p == id && !munmap(p, count * PAGE));
        // Make the allocator reclaim from the few frames that are not pinned.
        if (round % 20 == (int)id % 20) {
            void *big[64];
            int n = 0;
            while (n < 64 && (big[n] = mmap(NULL, 16 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1,
                                            0)) != MAP_FAILED)
                n++;
            while (n)
                assert(!munmap(big[--n], 16 << 20));
        }
    }
}

int main(void)
{
    assert(!mkdir("/mnt", 0755) && !mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    fd = open("/mnt/text", O_CREAT | O_RDWR, 0600);
    assert(fd >= 0);
    static size_t block[512];
    for (size_t i = 0; i < PAGES; i++) {
        block[0] = i;
        block[511] = ~i;
        assert(write(fd, block, PAGE) == PAGE);
    }
    assert(!fsync(fd));

    double free = remap();

    // Pin in ever smaller steps. The first refusal or the last page ends it.
    static struct {
        void *p;
        size_t count;
    } held[512];

    size_t page = 0, n = 0;
    for (size_t step = 256; step; step /= 4)
        while (page + step <= CACHE) {
            void *p = map(page, step, PROT_READ, MAP_PRIVATE);
            if (p == MAP_FAILED)
                break;
            assert(n < 512);
            held[n].p = p;
            held[n++].count = step;
            page += step;
        }
    double full = remap();
    printf("remap %lu pages: %.1f ms, cache pinned %.1f ms\n", PART, free * 1e3, full * 1e3);
    fflush(stdout);
    assert(full < free * 10 + .05);

    void *whole = map(0, PAGES, PROT_READ, MAP_PRIVATE);
    assert(whole != MAP_FAILED);
    verify(whole, 0, PAGES);

    cpu_set_t set;
    assert(!sched_getaffinity(0, sizeof set, &set));
    int workers = CPU_COUNT(&set) + 1;
    for (int i = 0; i < workers; i++) {
        pid_t pid = fork();
        assert(pid >= 0);
        if (!pid) {
            worker(i + 1);
            _exit(0);
        }
    }
    for (int i = 0; i < workers; i++) {
        int status;
        // An OOM kill is legitimate under memory pressure, a failed assert is not.
        assert(wait(&status) > 0);
        assert(!status || (WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL));
    }
    verify(whole, 0, PAGES);
    assert(!munmap(whole, PAGES * PAGE));
    while (n--)
        assert(!munmap(held[n].p, held[n].count * PAGE));
    // A shared mapping needs the real frames, so no pin may have leaked.
    void *p = map(0, CACHE - 512, PROT_READ, MAP_SHARED);
    assert(p != MAP_FAILED);
    verify(p, 0, CACHE - 512);
    assert(!munmap(p, (CACHE - 512) * PAGE) && !close(fd) && !umount("/mnt") && !rmdir("/mnt"));
    puts("pinstress ok");
    return 0;
}
