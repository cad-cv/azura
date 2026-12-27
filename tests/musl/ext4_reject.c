// Change one superblock flag per attempt on a private image. Restore
// before exit so host e2fsck can independently check the disk.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void)
{
    const unsigned flags[][2] = {{96, 65536}, {96, 32768},       {100, 512}, {96, 131072}, {100, 32768},
                                 {96, 128},   {96, 8},           {96, 16},   {96, 1},      {100, 1024},
                                 {92, 4},     {100, 0x80000000}, {58, 0}};
    int fd = open("/dev/vda", O_RDWR);
    assert(fd >= 0 && !mkdir("/mnt", 0755));
    for (unsigned i = 0; i < sizeof flags / sizeof *flags; i++) {
        unsigned offset = 1024 + flags[i][0], orig;
        assert(pread(fd, &orig, 4, offset) == 4);
        unsigned val = flags[i][1] ? orig | flags[i][1] : orig & ~1u;
        assert(pwrite(fd, &val, 4, offset) == 4);
        int rc = mount("/dev/vda", "/mnt", "ext4", 0, NULL);
        if (i < 11)
            assert(rc == -1 && errno == EINVAL);
        else {
            assert(!rc);
            assert(mount(NULL, "/mnt", NULL, MS_REMOUNT, NULL) == -1 && errno == EROFS);
            assert(!umount("/mnt"));
        }
        assert(pwrite(fd, &orig, 4, offset) == 4);
    }
    assert(!fsync(fd) && !close(fd) && !rmdir("/mnt"));
    return 0;
}
