// Grow a linear directory, edit a real hash-indexed one and check fast
// and block symlinks, hard link identity and unlinked descriptor lifetime.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

int main(void)
{
    assert(!mkdir("/mnt", 0755));
    struct statfs base, after;
    char path[100], slow[128] = "", buf[128];
    for (int i = 0; i < 40; i++)
        strcat(slow, "./");
    strcat(slow, "other");
    for (int boot = 0; boot < 2; boot++) {
        assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL) && !chdir("/mnt"));
        if (!boot) {
            assert(!statfs(".", &base));
            assert(!mkdir("d", 0750));
            for (int i = 0; i < 1000; i++) {
                sprintf(path, "d/file-%04d", i);
                int f = open(path, O_RDWR | O_CREAT | O_EXCL, 0644);
                assert(f >= 0 && !close(f));
            }
            assert(!link("d/file-0001", "other"));
            assert(!symlink("other", "short") && !symlink(slow, "long"));
            assert(!link("other", "many/added") && !unlink("many/42"));
        }
        struct stat a, b;
        assert(!stat("short", &a) && a.st_nlink == 3);
        assert(!stat("long", &b) && a.st_ino == b.st_ino);
        assert(readlink("long", buf, sizeof buf) == (ssize_t)strlen(slow) && !memcmp(buf, slow, strlen(slow)));
        assert(!stat("many/added", &b) && b.st_ino == a.st_ino);
        assert(stat("many/42", &b) < 0 && errno == ENOENT && !stat("many/999", &b));
        assert(rmdir("d") < 0 && errno == ENOTEMPTY);
        if (boot) {
            assert(!unlink("long") && !unlink("short") && !unlink("many/added"));
            for (int i = 0; i < 1000; i++) {
                sprintf(path, "d/file-%04d", i);
                assert(!unlink(path));
            }
            assert(!rmdir("d"));
            int fd = open("other", O_RDWR);
            assert(fd >= 0 && !unlink("other") && write(fd, "hi", 2) == 2);
            assert(!fstat(fd, &a) && !a.st_nlink && !chdir("/"));
            assert(umount("/mnt") < 0 && errno == EBUSY);
            assert(!close(fd) && !statfs("/mnt", &after));
            assert(after.f_bfree == base.f_bfree && after.f_ffree == base.f_ffree + 1);
        }
        assert(!chdir("/") && !umount("/mnt"));
    }
    assert(!rmdir("/mnt"));
    return 0;
}
