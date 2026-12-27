// Rename over a live victim, relocate a directory and validate links,
// partial tails, sparse regrowth and O_TRUNC through two remounts.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void)
{
    assert(!mkdir("/mnt", 0755));
    for (int i = 0; i < 3; i++) {
        assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL) && !chdir("/mnt"));
        struct stat a, b;
        if (!i) {
            assert(!mkdir("a", 0755) && !mkdir("b", 0755) && !mkdir("a/sub", 0755));
            assert(rename("a", "a/sub/loop") < 0 && errno == EINVAL);
            assert(!rename("a/sub", "b/sub") && !mkdir("a/over", 0700));
            assert(!rename("b/sub", "a/over") && !rename("a/over", "a/sub"));
            int f = open("a/sub/first", O_RDWR | O_CREAT, 0644), victim = open("b/x", O_RDWR | O_CREAT, 0644);
            assert(f >= 0 && victim >= 0 && write(victim, "v", 1) == 1);
            assert(pwrite(f, "ABC", 3, 4095) == 3 && pwrite(f, "Z", 1, 9000) == 1);
            assert(!rename("a/sub/first", "a/sub/second") && !rename("a/sub/second", "b/x"));
            assert(!fstat(victim, &a) && !a.st_nlink && a.st_size == 1);
            assert(!close(victim) && !ftruncate(f, 4097) && !close(f));
            assert(!truncate("b/x", 10000));
        }
        assert(!stat("a", &a) && a.st_nlink == 3 && !stat("b", &b) && b.st_nlink == 2);
        assert(!stat("b/x", &a) && a.st_size == (i == 2 ? 0 : 10000));
        if (i == 1) {
            char c;
            int f = open("b/x", O_RDONLY);
            assert(f >= 0 && pread(f, &c, 1, 4096) == 1 && c == 'B');
            assert(pread(f, &c, 1, 4097) == 1 && !c && pread(f, &c, 1, 9000) == 1 && !c);
            assert(!close(f) && !close(open("b/x", O_WRONLY | O_TRUNC)));
        }
        assert(!chdir("/") && !umount("/mnt"));
    }
    assert(!rmdir("/mnt"));
    return 0;
}
