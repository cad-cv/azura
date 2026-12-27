// Reserve more than a flex group, exhaust the disk and check that a
// failed reservation left all prior allocations and counts intact.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

int main(void)
{
    assert(!mkdir("/mnt", 0755));
    struct statfs base, now;
    for (int i = 0; i < 2; i++) {
        assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
        int fd = open("/mnt/reserve", O_RDWR);
        assert(fd >= 0 && !fstatfs(fd, &now));
        if (!i) {
            base = now;
            assert(fallocate(fd, 0, 0, base.f_blocks * 4096LL) == -1 && errno == ENOSPC);
            assert(!fstatfs(fd, &now) && now.f_bfree == base.f_bfree);
            assert(!fallocate(fd, 1, 0, 40000LL * 4096));
            assert(lseek(fd, 0, SEEK_END) == 0);
            assert(!fallocate(fd, 0, 0, 4097));
        }
        assert(!fstatfs(fd, &now) && now.f_bfree + 40000 == base.f_bfree);
        assert(now.f_ffree == base.f_ffree);
        char c = 1;
        assert(pread(fd, &c, 1, 4096) == 1 && !c);
        assert(!close(fd) && !umount("/mnt"));
    }
    assert(!rmdir("/mnt"));
    return 0;
}
