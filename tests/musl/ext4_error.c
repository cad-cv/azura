// QEMU blkdebug injects a single read failure on sector eight.
// Check EIO and ensure the failed cache fill cannot poison retry.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

int main(void)
{
    int fd = open("/dev/vda", O_RDONLY);
    unsigned char b[4096];
    assert(fd >= 0);
    assert(pread(fd, b, sizeof b, 4096) == -1 && errno == EIO);
    assert(pread(fd, b, sizeof b, 4096) == sizeof b);
    assert(read(fd, b, sizeof b) == sizeof b && b[1080] == 0x53 && b[1081] == 0xef);
    assert(!close(fd));
    return 0;
}
