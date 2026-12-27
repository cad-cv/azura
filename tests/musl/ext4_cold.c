// System calls on memory mapped from ext4 whose pages are only on the disk,
// as private copies and shared. The scenarios are in cold.h and coldproc.h.
#include "coldproc.h"
#include <sys/mount.h>

static char *attach(int flags)
{
    assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    int fd = open("/mnt/area", O_RDWR | O_CREAT, 0600);
    assert(fd >= 0 && !ftruncate(fd, COLD_PAGES * PAGE));
    char *p = mmap(COLD_BASE, COLD_PAGES * PAGE, 3, MAP_FIXED | flags, fd, 0);
    assert(p == COLD_BASE && !close(fd));
    return p;
}

int main(void)
{
    assert(!mkdir("/mnt", 0755));
    scratch = "/mnt/scratch";
    for (int shared = 0; shared < 2; shared++) {
        char *p = attach(MAP_SHARED);
        memset(p, 0, COLD_PAGES * PAGE);
        hot = true;
        scenarios(shared);
        assert(!munmap(p, COLD_PAGES * PAGE) && !umount("/mnt"));
        // Mounting again empties the cache.
        p = attach(shared ? MAP_SHARED : MAP_PRIVATE);
        static unsigned char in[COLD_PAGES];
        unsigned resident = 0;
        assert(!mincore(p, COLD_PAGES * PAGE, in));
        for (unsigned i = 0; i < COLD_PAGES; i++)
            resident += in[i];
        assert(!resident);
        hot = false;
        scenarios(shared);
        assert(!munmap(p, COLD_PAGES * PAGE) && !umount("/mnt"));
    }
    assert(!rmdir("/mnt"));
    puts("ext4_cold ok");
}
