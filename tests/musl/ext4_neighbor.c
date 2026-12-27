// QEMU blkdebug fails every read that touches block 20000. Reads of whole runs
// around it must return the good blocks, and EIO for the bad one alone.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#define BAD 20000L
#define PAGE 4096L

int main(void)
{
    static char b[64 * PAGE];
    int fd = open("/dev/vda", O_RDONLY);
    assert(fd >= 0);
    for (int i = 0; i < 2; i++) {
        // Good blocks first, with the bad one in the same request.
        assert(pread(fd, b, sizeof b, (BAD - 8) * PAGE) == 8 * PAGE);
        assert(pread(fd, b, PAGE, (BAD - 1) * PAGE) == PAGE);
        assert(pread(fd, b, sizeof b, BAD * PAGE) == -1 && errno == EIO);
        assert(pread(fd, b, sizeof b, (BAD + 1) * PAGE) == sizeof b);
    }
    // Sequential reads, whose readahead runs into it.
    assert(lseek(fd, (BAD - 512) * PAGE, SEEK_SET) >= 0);
    for (int i = 0; i < 512; i++)
        assert(read(fd, b, PAGE) == PAGE);
    assert(read(fd, b, PAGE) == -1 && errno == EIO);
    assert(!close(fd));
    return 0;
}
