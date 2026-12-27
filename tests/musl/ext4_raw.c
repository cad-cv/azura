// Force dirty eviction and verify all four sync entry points.
// The second QEMU boot checks persistence in the unused boot sector.
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void)
{
    int fd = open("/dev/vda", O_RDWR);
    struct stat st;
    assert(fd >= 0 && !fstat(fd, &st) && S_ISBLK(st.st_mode));
    unsigned long size;
    int sector;
    assert(!ioctl(fd, BLKGETSIZE64, &size) && size == (unsigned long)st.st_size);
    assert(!ioctl(fd, BLKSSZGET, &sector) && sector == 512);
    int only = open("/dev/vda", O_RDWR | O_EXCL);
    assert(only >= 0 && !close(only));
    unsigned boot;
    assert(pread(fd, &boot, 4, 0) == 4 && boot < 2);
    printf("boot %u\n", boot);
    boot++;
    assert(pwrite(fd, &boot, 4, 0) == 4);
    for (long i = 1; i <= 520; i++) {
        char buf[4096];
        assert(pread(fd, buf, sizeof buf, i * 4096) == sizeof buf);
        assert(pwrite(fd, buf, sizeof buf, i * 4096) == sizeof buf);
    }
    char copy[8192];
    assert(pread(fd, copy, sizeof copy, 4000) == sizeof copy);
    assert(pwrite(fd, copy, sizeof copy, 4000) == sizeof copy);
    assert(!fsync(fd) && !fdatasync(fd) && !syncfs(fd));
    sync();
    assert(!close(fd));
    return 0;
}
