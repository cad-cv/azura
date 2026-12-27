// Force late failure of the first extent split and inode exhaustion.
// Neither operation may leak an allocation or publish a partial edit.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

int main(void)
{
    assert(!mkdir("/mnt", 0755) && !mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    assert(!chdir("/mnt"));
    struct statfs base, now;
    assert(!statfs(".", &base));
    int f = open("split", O_RDWR | O_CREAT, 0644), g = open("fill", O_RDWR | O_CREAT, 0644);
    assert(f >= 0 && g >= 0);
    for (int i = 0; i < 4; i++)
        assert(pwrite(f, "x", 1, i * 8192) == 1);
    assert(!statfs(".", &now));
    assert(!fallocate(g, 0, 0, (now.f_bfree - 1) * 4096LL));
    assert(!statfs(".", &now) && now.f_bfree == 1);
    assert(pwrite(f, "!", 1, 4 * 8192) == -1 && errno == ENOSPC);
    assert(lseek(f, 0, SEEK_END) == 3 * 8192 + 1);
    assert(!statfs(".", &now) && now.f_bfree == 1);
    assert(!close(g) && !unlink("fill"));
    assert(pwrite(f, "!", 1, 4 * 8192) == 1 && !close(f) && !unlink("split"));
    char path[32];
    for (unsigned i = 0; i < base.f_ffree; i++) {
        sprintf(path, "i%u", i);
        assert(!close(open(path, O_CREAT | O_EXCL | O_RDWR, 0600)));
    }
    assert(open("no", O_CREAT | O_RDWR, 0600) < 0 && errno == ENOSPC);
    assert(access("no", F_OK) < 0 && errno == ENOENT);
    for (unsigned i = 0; i < base.f_ffree; i++) {
        sprintf(path, "i%u", i);
        assert(!unlink(path));
    }
    assert(!statfs(".", &now) && now.f_bfree == base.f_bfree && now.f_ffree == base.f_ffree);
    assert(!chdir("/") && !umount("/mnt") && !rmdir("/mnt"));
    return 0;
}
