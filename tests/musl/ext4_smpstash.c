// Pages of files that are mapped on one CPU and unmapped on another, while the
// files are replaced and larger ones push them out of the cache (kernel/stash.h).
// A frame that is freed too early shows contents of another file, one that is
// never given back is missing at the end.
#include "smp.h"
#include <stdbool.h>
#include <sys/mount.h>
#include <sys/stat.h>

#define FILES 6
#define PAGES 48
#define WORDS 512
#define BIG (31 * 256) // pages, most of what the cache of a test kernel holds
static struct shared { atomic_int stop, looks, gone; atomic_uint stamp; } *shared;

static void name(char *path, int i) { snprintf(path, 64, "/mnt/s%d", i); }

// Every word names the version of the file and its page.
static void create(int i)
{
    static uint64_t page[WORDS];
    char path[64], fresh[64];
    name(path, i);
    snprintf(fresh, sizeof fresh, "/mnt/s-%d", i);
    uint64_t version = (uint64_t)atomic_fetch_add(&shared->stamp, 1) << 16;
    int fd = open(fresh, O_CREAT | O_TRUNC | O_RDWR, 0644);
    assert(fd >= 0);
    for (int p = 0; p < PAGES; p++) {
        for (int k = 0; k < WORDS; k++)
            page[k] = version | p;
        assert(write(fd, page, sizeof page) == sizeof page);
    }
    assert(!close(fd) && !rename(fresh, path));
}

static void look(int self, double end)
{
    int count = cpus();
    for (unsigned i = self; now() < end; i++) {
        char path[64];
        name(path, i % FILES);
        pin(i % count);
        int fd = open(path, O_RDONLY);
        assert(fd >= 0);
        volatile uint64_t *at = mmap(NULL, PAGES * 4096, PROT_READ, MAP_PRIVATE, fd, 0);
        assert(at != MAP_FAILED && !close(fd));
        uint64_t version = at[0];
        for (int turn = 0; turn < 2; turn++) {
            for (int p = 0; p < PAGES; p++)
                if (at[p * WORDS] != (version | p) || at[p * WORDS + WORDS - 1] != (version | p)) {
                    printf("page %d has %lx, not %lx\n", p, (long)at[p * WORDS], (long)(version | p)), fflush(stdout);
                    _exit(1);
                }
            pin((i * 7 + turn) % count);
        }
        if (i % 4 == 0) { // another owner of the leaves, which ends elsewhere
            pid_t pid = fork();
            assert(pid >= 0);
            if (!pid) {
                pin((i + 3) % count);
                _exit(at[(PAGES - 1) * WORDS] != (version | (PAGES - 1)));
            }
            int status;
            assert(waitpid(pid, &status, 0) == pid && !status);
        }
        assert(!munmap((void *)at, PAGES * 4096));
        atomic_fetch_add(&shared->looks, 1);
    }
}

// Reads more than fits next to the others, so that their blocks have to go.
static void press(void)
{
    static char data[1 << 16];
    int fd = open("/mnt/s-big", O_RDONLY);
    assert(fd >= 0);
    while (!shared->stop) {
        assert(!lseek(fd, 0, SEEK_SET));
        while (read(fd, data, sizeof data) > 0 && !shared->stop)
            ;
        atomic_fetch_add(&shared->gone, 1);
    }
}

static void clean(void)
{
    char path[64];
    for (int i = 0; i < FILES; i++)
        name(path, i), unlink(path);
}

static void round_of(double seconds)
{
    int looks = 2 * cpus() + 1, all = looks + 2;
    pid_t pid[64];
    assert(all <= 64);
    shared->stop = 0;
    for (int i = 0; i < FILES; i++)
        create(i);
    double end = now() + seconds;
    for (int i = 0; i < all; i++) {
        assert((pid[i] = fork()) >= 0);
        if (pid[i])
            continue;
        if (i < looks)
            look(i, end);
        else if (i == looks)
            press();
        else
            for (int k = 0; !shared->stop; k++)
                create(k % FILES), usleep(2000);
        _exit(0);
    }
    int bad = 0, status;
    for (int i = 0; i < all; i++) {
        if (i == looks)
            shared->stop = 1;
        assert(waitpid(pid[i], &status, 0) == pid[i]);
        bad += status != 0;
    }
    clean();
    assert(!bad);
}

int main(void)
{
    printf("cpus=%d\n", cpus());
    assert(!mkdir("/mnt", 0755) || errno == EEXIST);
    assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(shared != MAP_FAILED);
    int fd = open("/mnt/s-big", O_CREAT | O_TRUNC | O_RDWR, 0644);
    static char data[1 << 16];
    assert(fd >= 0);
    for (int i = 0; i < BIG / 16; i++)
        assert(write(fd, data, sizeof data) == sizeof data);
    assert(!close(fd));
    round_of(.5);
    round_of(3);
    assert(!unlink("/mnt/s-big") && !umount("/mnt") && !rmdir("/mnt"));
    printf("looks %d, versions %u, passes %d\n", shared->looks, shared->stamp, shared->gone);
    assert(shared->looks > 20);
    puts("smpstash ok");
}
