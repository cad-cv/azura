// Private copies of file pages on many CPUs at once, each of which drops the
// last mapping of a frame that was stored to behind the back of the cache.
#include "smp.h"
#include <sys/mount.h>
#include <sys/stat.h>
#define PAGES 2048
#define SIZE (PAGES * 4096L)
static atomic_int *phase, *done;
static void await(atomic_int *p, int v) { while (*p != v) sched_yield(); }
int main(void)
{
    int n = cpus() < 2 ? 2 : cpus(), rounds = 15, status;
    setbuf(stdout, NULL);
    printf("cpus=%d\n", cpus());
    phase = mmap(NULL, 4096, 3, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    done = phase + 64;
    assert(!mkdir("/mnt", 0755));
    for (int i = 0; i < n; i++)
        if (!fork()) {
            long each = PAGES / n, bad = 0;
            for (int r = 0; r < rounds; r++) {
                await(phase, 3 * r + 1);
                int fd = open("/mnt/cow", O_RDONLY);
                volatile char *q = mmap(NULL, each * 4096, 3, MAP_PRIVATE, fd, i * each * 4096);
                assert(q != MAP_FAILED);
                for (int j = 0; j < each; j++)
                    bad += q[j * 4096L] != 'a';
                close(fd);
                ++*done;
                await(phase, 3 * r + 2);
                for (int j = 0; j < each; j++)
                    q[j * 4096L + 1] = 'p';
                assert(!munmap((void *)q, each * 4096));
                ++*done;
            }
            _exit(bad != 0);
        }
    for (int r = 0; r < rounds; r++) {
        assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
        int fd = open("/mnt/cow", O_RDWR | O_CREAT, 0644);
        static char block[4096];
        memset(block, 'a', sizeof block);
        for (int j = 0; j < PAGES; j++)
            assert(pwrite(fd, block, 4096, j * 4096L) == 4096);
        char *p = mmap(NULL, SIZE, 3, MAP_SHARED, fd, 0);
        assert(p != MAP_FAILED);
        for (int j = 0; j < PAGES; j++)
            p[j * 4096L] = 'a';
        assert(!fsync(fd));
        *done = 0;
        *phase = 3 * r + 1;
        await(done, n);
        for (int j = 0; j < PAGES; j++)
            p[j * 4096L] = 'b'; // no fault, nobody knows
        assert(!munmap(p, SIZE));
        *done = 0;
        *phase = 3 * r + 2;
        await(done, n);
        assert(!fsync(fd) && !close(fd));
        while (umount("/mnt")) assert(errno == EBUSY), sched_yield();
        assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
        fd = open("/mnt/cow", O_RDONLY);
        int lost = 0;
        for (int j = 0; j < PAGES; j++)
            assert(pread(fd, block, 4096, j * 4096L) == 4096), lost += block[0] != 'b';
        printf("round %d lost %d\n", r, lost);
        assert(!lost && !close(fd) && !unlink("/mnt/cow") && !umount("/mnt"));
    }
    for (int i = 0; i < n; i++)
        assert(wait(&status) > 0 && !status);
    assert(!rmdir("/mnt"));
    puts("smpcow ok");
}
