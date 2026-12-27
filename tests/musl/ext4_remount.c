// Check 1000 writable mount cycles with real inode and block churn.
// The persistent file and the guest heap and page baselines must survive.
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
    long pages = syscall(10000), heap = syscall(10005);
    struct statfs base, now;
    for (int i = 0; i < 1000; i++) {
        assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
        int f = open("/mnt/count", O_RDWR | (i ? 0 : O_CREAT), 0644), j;
        assert(f >= 0);
        if (!i) {
            int reader = open("/mnt/count", O_RDONLY), alias = dup(f);
            assert(reader >= 0 && alias >= 0 && !close(f));
            assert(!mount(NULL, "/mnt", NULL, MS_REMOUNT, NULL));
            assert(mount(NULL, "/mnt", NULL, MS_REMOUNT | MS_RDONLY, NULL) == -1 && errno == EBUSY);
            assert(write(alias, "x", 1) == 1 && !close(alias));
            assert(!mount(NULL, "/mnt", NULL, MS_REMOUNT | MS_RDONLY, NULL));
            assert(!statfs("/mnt", &now) && (now.f_flags & MS_RDONLY));
            assert(open("/mnt/count", O_WRONLY) == -1 && errno == EROFS);
            char c;
            assert(read(reader, &c, 1) == 1 && c == 'x');
            assert(!mount(NULL, "/mnt", NULL, MS_REMOUNT, NULL));
            assert(!statfs("/mnt", &now) && !(now.f_flags & MS_RDONLY));
            assert(!close(reader));
            f = open("/mnt/count", O_RDWR);
            assert(f >= 0);
        }
        if (i)
            assert(read(f, &j, sizeof j) == sizeof j && j == i - 1);
        assert(pwrite(f, &i, sizeof i, 0) == sizeof i && !close(f));
        if (!i)
            assert(!statfs("/mnt", &base));
        assert(!mkdir("/mnt/each", 0700) && !rmdir("/mnt/each"));
        assert(!statfs("/mnt", &now) && now.f_bfree == base.f_bfree && now.f_ffree == base.f_ffree);
        assert(!umount("/mnt"));
        assert(syscall(10000) == pages && syscall(10005) == heap);
    }
    assert(!rmdir("/mnt"));
    return 0;
}
