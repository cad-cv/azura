// The host kills the first guest while it overwrites durable data.
// The next guest must mount the dirty filesystem safely and see the prefix.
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
    assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    int fd = open("/mnt/live", O_RDONLY);
    if (fd < 0) {
        assert(errno == ENOENT);
        fd = open("/mnt/live", O_CREAT | O_RDWR, 0600);
        static unsigned data[16384];
        assert(fd >= 0 && write(fd, "stable", 6) == 6);
        assert(pwrite(fd, data, sizeof data, 4096) == sizeof data && !fsync(fd));
        for (unsigned i = 1;; i++) {
            for (unsigned j = 0; j < 16384; j++)
                data[j] = i + j;
            assert(pwrite(fd, data, sizeof data, 4096) == sizeof data && !fsync(fd));
            if (i == 3) {
                puts("overwrite loop");
                fflush(stdout);
            }
        }
    }
    char c;
    assert(read(fd, &c, 1) == 1 && c == 's');
    assert(open("/mnt/live", O_WRONLY) < 0 && errno == EROFS);
    assert(!close(fd) && !umount("/mnt") && !rmdir("/mnt"));
    return 0;
}
