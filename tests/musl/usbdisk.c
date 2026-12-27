// USB storage next to a virtio disk is raw /dev/sda. Checks contents, unaligned
// and concurrent access, fsync, the end of the device and unplugging.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define SIZE (16L << 20)
static unsigned char buf[200000];

static void mark(const char *s)
{
    puts(s);
    fflush(stdout);
}

static uint32_t word(long at) // written by the host
{
    return at / 4 * 2654435761u;
}

static void check(int fd, long at, long len)
{
    assert(pread(fd, buf, len, at) == len);
    for (long i = (4 - at % 4) % 4; i + 4 <= len; i += 4) {
        uint32_t v;
        memcpy(&v, buf + i, 4);
        assert(v == word(at + i));
    }
}

static void alarmed(int sig) { (void)sig; }

int main(void)
{
    struct stat st;
    unsigned long size;
    int fd = open("/dev/sda", O_RDWR), sector;
    assert(fd >= 0 && !fstat(fd, &st) && S_ISBLK(st.st_mode) && st.st_rdev == 0x800);
    assert(!ioctl(fd, 0x80081272, &size) && size == SIZE && !ioctl(fd, 0x1268, &sector) && sector == 512);
    assert(lseek(fd, 0, SEEK_END) == SIZE && read(fd, buf, 1) == 0 && !lseek(fd, 0, SEEK_SET));
    check(fd, 0, 4096);
    check(fd, 32768 - 6, 100001);
    check(fd, SIZE - 8, 8);
    assert(pread(fd, buf, 100, SIZE - 10) == 10);
    assert(pwrite(fd, buf, 1, SIZE) < 0 && errno == ENOSPC);
    assert(pread(fd, (void *)1, 4096, 0) < 0 && errno == EFAULT);

    // A bad sector fails its reads and nothing else, even in a longer one.
    for (int i = 0; i < 2; i++) {
        assert(pread(fd, buf, 4096, 12L << 20) < 0 && errno == EIO);
        assert(pread(fd, buf, 8192, (12L << 20) - 4096) == 4096);
        check(fd, (12L << 20) + 32768, 4096);
    }

    // More than the cache holds, so changes must reach the device and return.
    for (int pass = 0; pass < 2; pass++)
        for (long at = 4L << 20; at < 8L << 20; at += 100000) {
            if (!pass) {
                memset(buf, at / 100000 + 1, 100000);
                assert(pwrite(fd, buf, 100000, at) == 100000);
            } else {
                assert(pread(fd, buf, 100000, at) == 100000);
                for (int i = 0; i < 100000; i++)
                    assert(buf[i] == at / 100000 + 1);
            }
        }
    assert(!fsync(fd));

    // A vector crosses chunks, and the file position follows every segment.
    char a[5] = "", b[40000];
    struct iovec v[] = {{a, 5}, {b, sizeof b}};
    assert(lseek(fd, (4L << 20) + 99998, SEEK_SET) > 0);
    long n = readv(fd, v, 2);
    assert(n == 40005 && a[1] == 42 && a[2] == 43 && lseek(fd, 0, SEEK_CUR) == (4L << 20) + 99998 + n);
    // Every segment may have to wait, with and without an offset.
    struct iovec w[] = {{buf, 70001}, {NULL, 0}, {buf + 70001, 1}, {buf + 70002, 90000}};
    assert(preadv(fd, w, 4, 1L << 20) == 160002);
    for (int i = 0; i + 4 <= 160002; i += 4)
        assert(!memcmp(buf + i, &(uint32_t){word((1L << 20) + i)}, 4));
    assert(lseek(fd, 14L << 20, SEEK_SET) == 14L << 20 && writev(fd, w, 4) == 160002);
    assert(lseek(fd, 0, SEEK_CUR) == (14L << 20) + 160002);
    memset(buf, 0, 160002);
    assert(pread(fd, buf, 160002, 14L << 20) == 160002);
    for (int i = 0; i + 4 <= 160002; i += 4)
        assert(!memcmp(buf + i, &(uint32_t){word((1L << 20) + i)}, 4));

    for (int c = 0; c < 4; c++)
        if (!fork()) {
            unsigned x = c + 1;
            fd = open("/dev/sda", O_RDWR);
            for (int i = 0; i < 200; i++) {
                x = x * 1103515245 + 12345;
                check(fd, x % (3L << 20), 1 + x / 7 % 9000);
                memset(buf, c, 777);
                assert(pwrite(fd, buf, 777, (9L << 20) + c * 777) == 777);
            }
            assert(!fsync(fd));
            _exit(0);
        }
    for (int c = 0, status; c < 4; c++)
        assert(wait(&status) > 0 && !status);
    for (int c = 0; c < 4; c++) {
        assert(pread(fd, buf, 777, (9L << 20) + c * 777) == 777);
        for (int i = 0; i < 777; i++)
            assert(buf[i] == c);
    }

    // Signals during reads neither lose nor repeat data.
    struct sigaction sa = {.sa_handler = alarmed};
    sigaction(SIGALRM, &sa, NULL);
    ualarm(1000, 1000);
    for (long at = 0; at < 3L << 20;) {
        lseek(fd, at, SEEK_SET);
        n = read(fd, buf, 65536);
        if (n < 0) {
            assert(errno == EINTR);
            continue;
        }
        for (long i = 0; i + 4 <= n; i += 4)
            assert(!memcmp(buf + i, &(uint32_t){word(at + i)}, 4));
        at += n & ~3L;
    }
    ualarm(0, 0);

    mark("unplug ready");
    while (!access("/dev/sda", F_OK))
        usleep(10000);
    assert(pread(fd, buf, 512, 0) < 0 && errno == EIO);
    mark("plug ready");
    int again;
    while ((again = open("/dev/sda", O_RDONLY)) < 0)
        usleep(10000);
    assert(pread(fd, buf, 512, 0) < 0 && errno == EIO);
    check(again, 0, 8192);
    assert(!close(fd) && !close(again));

    // Plugging in again must not cost memory, but may move heap objects.
    long pages = syscall(10000);
    mark("unplug again");
    while (!access("/dev/sda", F_OK))
        usleep(10000);
    mark("plug again");
    while ((again = open("/dev/sda", O_RDONLY)) < 0)
        usleep(10000);
    assert(!close(again));
    assert(syscall(10000) >= pages - 2);
    mark("usbdisk ok");
}
