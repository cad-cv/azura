// Traverse a real depth-three tree through its first and last leaves.
// An attempted tree edit must leave this read-only depth intact.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void)
{
    assert(!mkdir("/mnt", 0755) && !mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    int fd = open("/mnt/deep", O_RDWR);
    char c;
    off_t last = 8LL * 340 * 340 * 4096;
    assert(fd >= 0 && pread(fd, &c, 1, 0) == 1 && c == 'A');
    assert(pread(fd, &c, 1, last) == 1 && c == 'Z');
    assert(pread(fd, &c, 1, last - 4096) == 1 && !c);
    assert(pwrite(fd, "x", 1, 4096) < 0 && errno == EOPNOTSUPP);
    assert(!close(fd) && !umount("/mnt") && !rmdir("/mnt"));
    return 0;
}
