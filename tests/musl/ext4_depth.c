// Interleaved allocation forces eight external extent trees. Grow one
// beyond four full leaves, verify after remount and collapse it on shrink.
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

int main(void)
{
    assert(!mkdir("/mnt", 0755));
    struct statfs base, st;
    char path[] = "/mnt/f0";
    {
        assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
        int boot = access(path, F_OK) == 0;
        printf("boot %d\n", boot);
        if (!boot)
            assert(!statfs("/mnt", &base));
        int f[8];
        for (int i = 0; i < 8; i++) {
            path[6] = '0' + i;
            f[i] = open(path, O_RDWR | (boot ? 0 : O_CREAT), 0644);
            assert(f[i] >= 0);
        }
        if (boot)
            assert(pread(f[0], &base, sizeof base, 16) == sizeof base);
        else
            assert(pwrite(f[0], &base, sizeof base, 16) == sizeof base);
        for (int j = 0; j < 1400; j++) {
            for (int i = 0; i < (j < 100 ? 8 : 1); i++) {
                int value = j * 8 + i + 123, got;
                off_t off = j < 100 ? j * 4096 : j * 8192;
                if (!boot)
                    assert(pwrite(f[i], &value, 4, off) == 4);
                else
                    assert(pread(f[i], &got, 4, off) == 4 && got == value);
            }
        }
        for (int i = 0; i < 8; i++) {
            struct stat s;
            assert(!fstat(f[i], &s) && s.st_blocks == (i ? 101 : 1406) * 8);
            path[6] = '0' + i;
            if (boot) {
                assert(!ftruncate(f[i], 8192) && !fstat(f[i], &s) && s.st_blocks == 16);
                assert(!unlink(path));
            }
            assert(!close(f[i]));
        }
        if (boot)
            assert(!statfs("/mnt", &st) && st.f_bfree == base.f_bfree && st.f_ffree == base.f_ffree);
        assert(!umount("/mnt"));
    }
    assert(!rmdir("/mnt"));
    return 0;
}
