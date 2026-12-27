// Mappings of files in the block cache from more processes than CPUs: private
// copies, shared readers, stores through shared mappings, and the end of the
// file. What was stored has to be on the disk afterwards.
#include "smp.h"
#include <sys/mount.h>
#include <sys/stat.h>

#define PAGE 4096UL
#define PAGES 150
#define TAIL 100
#define ROUNDS 25

static void check_file(int fd)
{
    struct stat st;
    assert(!fstat(fd, &st) && st.st_size == PAGES * PAGE + TAIL);
    unsigned long *all = mmap(NULL, st.st_size, PROT_READ, MAP_SHARED, fd, 0);
    assert(all != MAP_FAILED);
    for (size_t i = 0; i < PAGES; i++)
        assert(all[i * 512] == ~i);
    char *end = (char *)all + PAGES * PAGE;
    for (size_t i = 0; i < PAGE; i++)
        assert(end[i] == (i < TAIL ? 'x' : 0));
    assert(!munmap(all, st.st_size));
}

static void reader(int fd, unsigned long id)
{
    for (int round = 0; round < ROUNDS; round++) {
        unsigned long *own = mmap(NULL, (PAGES + 1) * PAGE, 3, MAP_PRIVATE, fd, 0);
        assert(own != MAP_FAILED);
        for (size_t i = (round + id) % 3; i < PAGES; i += 3) {
            assert(own[i * 512] == ~i);
            own[i * 512] = id;
        }
        ((char *)own)[PAGES * PAGE + TAIL] = 7; // stays private
        for (size_t i = 0; i < PAGES; i++)
            assert(own[i * 512] == (i % 3 == (round + id) % 3 ? id : ~i));
        assert(!munmap(own, (PAGES + 1) * PAGE));
        check_file(fd);
    }
}

// Each writer counts in words of its own on pages that all of them map.
static void writer(int fd, unsigned id)
{
    for (int round = 0; round < ROUNDS; round++) {
        atomic_ulong *p = mmap(NULL, 8 * PAGE, 3, MAP_SHARED, fd, 0);
        assert(p != MAP_FAILED);
        for (size_t i = 0; i < 8; i++) {
            assert(p[i * 512 + id] == (unsigned long)round);
            p[i * 512 + id]++;
            p[i * 512 + 500]++;
        }
        assert(!munmap(p, 8 * PAGE));
    }
}

int main(void)
{
    int n = cpus() + 1, status;
    n = n > 9 ? 9 : n;
    assert(!mkdir("/mnt", 0755) && !mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    for (int pass = 0; pass < 2; pass++) {
        int fd = open("/mnt/map", O_CREAT | O_TRUNC | O_RDWR, 0600), out = open("/mnt/count", O_CREAT | O_TRUNC | O_RDWR, 0600);
        static char zero[8 * PAGE], tail[TAIL];
        assert(fd >= 0 && out >= 0 && write(out, zero, sizeof zero) == sizeof zero);
        for (size_t i = 0; i < PAGES; i++) {
            unsigned long page[512] = {~i};
            assert(write(fd, page, PAGE) == PAGE);
        }
        memset(tail, 'x', TAIL);
        assert(write(fd, tail, TAIL) == TAIL);
        pid_t pid[18];
        for (int i = 0; i < 2 * n; i++) {
            assert((pid[i] = fork()) >= 0);
            if (!pid[i]) {
                i < n ? reader(fd, i) : writer(out, i - n);
                _exit(0);
            }
        }
        for (int i = 0; i < 2 * n; i++)
            assert(waitpid(pid[i], &status, 0) == pid[i] && !status);
        assert(!close(fd) && !close(out));
        assert(!umount("/mnt") && !mount("/dev/vda", "/mnt", "ext4", 0, NULL));
        assert((fd = open("/mnt/map", O_RDONLY)) >= 0 && (out = open("/mnt/count", O_RDONLY)) >= 0);
        check_file(fd);
        for (size_t i = 0; i < 8; i++) {
            unsigned long page[512];
            assert(read(out, page, PAGE) == PAGE && page[500] == (unsigned long)n * ROUNDS);
            for (int j = 0; j < n; j++)
                assert(page[j] == ROUNDS);
        }
        assert(!close(fd) && !close(out) && !unlink("/mnt/map") && !unlink("/mnt/count"));
    }
    assert(!umount("/mnt") && !rmdir("/mnt"));
    return 0;
}
