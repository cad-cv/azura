// A file was changed through a mapping that is gone when it becomes a swap
// file. Its blocks must not be written home over pages that were swapped out.
#include "swap.h"
#include <sched.h>
#define N 256
int main(void)
{
    assert(!mkdir("/mnt", 0755) || errno == EEXIST);
    assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    int fd = open("/mnt/swap", O_RDWR | O_CREAT, 0600);
    assert(fd >= 0);
    make_swap(fd, N);
    assert(!fsync(fd));
    pid_t pid = fork();
    if (!pid) {
        char *m = mmap(NULL, N * PAGE, RW, MAP_SHARED, fd, 0);
        assert(m != MAP_FAILED);
        for (int i = 1; i < N; i++)
            m[i * PAGE] = 1;
        assert(!fsync(fd)); // clean now, still writable
        for (int i = 1; i < N; i++)
            memset(m + i * PAGE, 0xee, PAGE);
        assert(!munmap(m, N * PAGE));
        _exit(0);
    }
    int st;
    assert(waitpid(pid, &st, 0) == pid && !st);
    assert(!close(fd));
    assert(!swapon("/mnt/swap", 0));
    char *p = map(N / 2);
    fill(p, N / 2, 5);
    out(p, N / 2);
    printf("swapped %ld\n", swapped());
    sync();
    int bad = 0;
    for (size_t i = 0; i < N / 2; i++)
        for (size_t j = 0; j < PAGE; j += 512)
            if (*(uint64_t *)(p + i * PAGE + j) != ((i * 1000003 + j) ^ 5)) {
                if (!bad++)
                    printf("page %zu has %lx\n", i, *(uint64_t *)(p + i * PAGE + j));
                break;
            }
    printf("bad pages %d\n", bad);
    assert(!bad);
    assert(!swapoff("/mnt/swap") && !unlink("/mnt/swap") && !umount("/mnt") && !rmdir("/mnt"));
    puts("stashswap ok");
}
