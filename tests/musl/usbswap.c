// Swap on a raw USB partition and on the raw virtio disk at once: priorities,
// spilling over, both transports under one mapping, swapoff of each.
#include "swap.h"

#define FIRST 512u // pages of /dev/sda1
#define SECOND 4096u

static void prepare(const char *path, unsigned pages, int prio)
{
    int fd = open(path, O_RDWR);
    assert(fd >= 0);
    assert(swapon(path, 0) == -1 && errno == EINVAL);
    make_swap(fd, pages);
    assert(!fsync(fd) && !close(fd));
    assert(!swapon(path, SWAP_FLAG_PREFER | prio));
}

int main(void)
{
    prepare("/dev/sda1", FIRST, 7);
    prepare("/dev/vda", SECOND, 3);
    assert(value("/proc/meminfo", "SwapTotal") == (FIRST + SECOND - 2) * 4);
    assert(mount("/dev/vda", "/tmp", "ext4", 0, NULL) == -1 && errno == EBUSY);
    char *p = map(2000);
    for (unsigned round = 0; round < 3; round++) {
        fill(p, 2000, round);
        out(p, 2000);
        assert(swapped() == 2000 && value("/proc/meminfo", "SwapFree") == (FIRST + SECOND - 2 - 2000) * 4);
        check(p, 2000, round);
    }
    out(p, 2000);
    assert(!swapoff("/dev/sda1") && value("/proc/meminfo", "SwapTotal") == (SECOND - 1) * 4);
    check(p, 2000, 2);
    out(p, 2000);
    assert(!swapoff("/dev/vda") && !swapped());
    check(p, 2000, 2);
    assert(swapoff("/dev/vda") == -1 && errno == EINVAL);
    puts("usbswap ok");
    return 0;
}
