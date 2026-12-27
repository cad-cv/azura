// Demand paging from ext4 under pressure: processes on all CPUs map a file
// larger than the cache, read, store and call the kernel on evicted pages.
// Also write a file from its own mapping, fill holes and truncate under use.
#include "smp.h"
#include <setjmp.h>
#include <sys/mount.h>
#include <sys/stat.h>

#define PAGE 4096UL
#define PAGES 12288UL // 48 MiB, the test cache holds 32
#define WORDS (PAGE / 8)
static const char *big = "/mnt/big";
static uint64_t block[64 * WORDS];
static __thread sigjmp_buf escape;
static void caught(int sig) { (void)sig; siglongjmp(escape, 1); }

static uint64_t value(uint64_t page, uint64_t word) { return page << 32 | word << 1 | 1; }

static int build(void)
{
    int fd = open(big, O_RDWR | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0);
    for (uint64_t at = 0; at < PAGES; at += 64) {
        for (uint64_t i = 0; i < 64 * WORDS; i++)
            block[i] = value(at + i / WORDS, i % WORDS);
        assert(write(fd, block, sizeof block) == sizeof block);
    }
    return fd;
}

// Word 8 + id of each visited page counts the stores of one worker.
static void work(int fd, unsigned id)
{
    volatile uint64_t *shared = mmap(NULL, PAGES * PAGE, 3, MAP_SHARED, fd, 0);
    volatile uint64_t *own = mmap(NULL, PAGES * PAGE, 3, MAP_PRIVATE, fd, 0);
    assert(shared != MAP_FAILED && own != MAP_FAILED);
    uint64_t seed = id * 7919 + 1;
    int p[2];
    assert(!pipe(p));
    for (unsigned i = 0; i < 6000; i++) {
        seed = seed * 6364136223846793005 + 1442695040888963407;
        uint64_t page = (seed >> 33) % PAGES, *copy = block + (i % 32) * WORDS;
        volatile uint64_t *s = shared + page * WORDS, *o = own + page * WORDS;
        assert(s[0] == value(page, 0) && s[511] == value(page, 511));
        switch (i % 4) {
        case 0: s[8 + id] = ~value(page, 8 + id); break;
        case 1:
            if (page % 16 == id) {
                o[1] = 5;
                assert(o[2] == value(page, 2));
            }
            break;
        case 2: // the source may be gone by the time the kernel copies
            assert(write(p[1], (void *)(s + 100), 64) == 64 && read(p[0], copy, 64) == 64);
            assert(copy[0] == value(page, 100) && copy[7] == value(page, 107));
            break;
        default:
            assert(pread(fd, copy, PAGE, (long)(page * PAGE)) == PAGE && copy[300] == value(page, 300));
        }
        if (i % 1500 == 0)
            assert(!msync((void *)shared, PAGES * PAGE, i % 3000 ? MS_ASYNC : MS_SYNC));
    }
    _exit(0);
}

static void check(int fd)
{
    unsigned stored = 0;
    for (uint64_t at = 0; at < PAGES; at += 64) {
        assert(pread(fd, block, sizeof block, (long)(at * PAGE)) == sizeof block);
        for (uint64_t i = 0; i < 64 * WORDS; i++) {
            uint64_t want = value(at + i / WORDS, i % WORDS), word = i % WORDS;
            if (block[i] != want) {
                assert(word >= 8 && word < 12 && block[i] == ~want);
                stored++;
            }
        }
    }
    assert(stored > 4000 && stored <= 6000);
}

static void mount_again(void)
{
    assert(!umount("/mnt") && !mount("/dev/vda", "/mnt", "ext4", 0, NULL));
}

// Source and target of write are the same file, the source is not cached.
static void itself(void)
{
    int fd = open(big, O_RDWR);
    char *p = mmap(NULL, 200 * PAGE, 3, MAP_SHARED, fd, 0);
    assert(fd >= 0 && p != MAP_FAILED);
    assert(pwrite(fd, p + 100 * PAGE + 8, 8 * PAGE, 20 * PAGE + 8) == 8 * PAGE);
    uint64_t *w = (uint64_t *)(p + 20 * PAGE);
    assert(w[0] == value(20, 0) && w[1] == value(100, 1) && w[7 * WORDS + 9] == value(107, 9));
    assert(pwrite(fd, p + 150 * PAGE, 4 * PAGE, (long)(PAGES * PAGE)) == 4 * PAGE); // extends it
    assert(pread(fd, block, PAGE, (long)((PAGES + 3) * PAGE)) == PAGE && block[5] == value(153, 5));
    assert(pread(fd, p + 60 * PAGE, 2 * PAGE, 70 * PAGE) == 2 * PAGE); // reads into its own mapping
    assert(((uint64_t *)(p + 61 * PAGE))[3] == value(71, 3));
    assert(!munmap(p, 200 * PAGE) && !close(fd));
}

static void holes(void)
{
    struct sigaction sa = {.sa_handler = caught}, old;
    int fd = open("/mnt/holes", O_RDWR | O_CREAT, 0600);
    struct stat st;
    assert(fd >= 0 && !ftruncate(fd, 300 * PAGE) && !sigaction(SIGBUS, &sa, &old));
    char *p = mmap(NULL, 300 * PAGE, 3, MAP_SHARED, fd, 0);
    for (int i = 0; i < 300; i++)
        assert(!p[i * PAGE]);
    assert(!fstat(fd, &st) && st.st_blocks == 0);
    for (int i = 0; i < 300; i += 3)
        p[i * PAGE] = 'h';
    assert(!msync(p, 300 * PAGE, MS_SYNC) && !fstat(fd, &st) && st.st_blocks >= 800 && st.st_blocks < 900);
    int pid = fork();
    assert(pid >= 0);
    if (!pid) {
        volatile unsigned bus = 0;
        while (bus < 200)
            for (volatile unsigned i = 0; i < 300; i++)
                if (!sigsetjmp(escape, 1))
                    p[i * PAGE + 1] = 'c';
                else
                    bus++;
        _exit(0);
    }
    int status;
    while (waitpid(pid, &status, WNOHANG) == 0)
        assert(!ftruncate(fd, 10 * PAGE) && !ftruncate(fd, 300 * PAGE));
    assert(!status && !munmap(p, 300 * PAGE) && !close(fd) && !unlink("/mnt/holes") && !sigaction(SIGBUS, &old, NULL));
}

int main(void)
{
    assert(!mkdir("/mnt", 0755) && !mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    int fd = build(), status;
    for (unsigned id = 0; id < 4; id++) {
        int pid = fork();
        assert(pid >= 0);
        if (!pid)
            work(fd, id);
    }
    for (unsigned id = 0; id < 4; id++)
        assert(wait(&status) > 0 && !status);
    check(fd);
    close(fd);
    mount_again();
    fd = open(big, O_RDWR);
    check(fd); // everything reached the disk
    close(fd);
    mount_again();
    itself();
    holes();
    assert(!unlink(big) && !umount("/mnt") && !rmdir("/mnt"));
    puts("ext4_paging ok");
}
