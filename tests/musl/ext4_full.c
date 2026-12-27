// Fill a small flex_bg volume with writes, fail mkdir and data allocation,
// then prove exact free block and inode recovery across remount.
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
    struct statfs base, after;
    assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    assert(!statfs("/mnt", &base));
    int fd = open("/mnt/all", O_RDWR | O_CREAT, 0600);
    assert(fd >= 0);
    static char data[65536];
    ssize_t n;
    do
        n = write(fd, data, sizeof data);
    while (n > 0);
    assert(n < 0 && errno == ENOSPC && !fstatfs(fd, &after) && after.f_bfree == 0);
    assert(mkdir("/mnt/no", 0700) < 0 && errno == ENOSPC);
    assert(!fstatfs(fd, &after) && after.f_ffree + 1 == base.f_ffree);
    assert(!close(fd) && !umount("/mnt"));
    assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    assert(!unlink("/mnt/all"));
    for (int i = 0; i < 2; i++) {
        assert(!statfs("/mnt", &after) && after.f_bfree == base.f_bfree && after.f_ffree == base.f_ffree);
        assert(!umount("/mnt"));
        if (!i)
            assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    }
    assert(!rmdir("/mnt"));
    return 0;
}
