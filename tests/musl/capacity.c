// Check mounted tmpfs accounting, positional I/O and sparse zero fill.
// main measures exact page recovery after unlinking an open file.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/statfs.h>
#include <sys/sysinfo.h>
#include <unistd.h>

static unsigned char buf[65536];

int main(void)
{
    struct sysinfo info;
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
    char *p = mmap(NULL, 4096, 3, flags, -1, 0);
    assert(p != MAP_FAILED);
    p[4095] = 42;
    assert(mremap(p, 4096, 8192, 0) == p && p[4095] == 42 && !p[4096]);
    char *guard = mmap(p + 8192, 4096, 3, flags | MAP_FIXED, -1, 0);
    assert(guard == p + 8192);
    assert(mremap(p, 8192, 12288, 0) == MAP_FAILED && errno == ENOMEM);
    char *q = mremap(p, 8192, 12288, MREMAP_MAYMOVE);
    assert(q != MAP_FAILED && q != p && q[4095] == 42 && !q[8192]);
    assert(mremap(q, 12288, 4096, 0) == q && q[4095] == 42);
    assert(!munmap(q, 4096) && !munmap(guard, 4096));
    assert(!sysinfo(&info) && info.procs && info.freeram && info.totalram >= info.freeram);
    assert(!mount("tmpfs", "/tmp", "tmpfs", 0, NULL));
    struct statfs st;
    assert(!statfs("/tmp", &st) && st.f_bsize == 4096 && st.f_bavail == 32768);
    long before = syscall(10000);
    int fd = open("/tmp/file", O_CREAT | O_RDWR, 0600);
    assert(fd >= 0);
    assert(getpeername(fd, NULL, NULL) == -1 && errno == ENOTSOCK);
    assert(getpeername(-1, NULL, NULL) == -1 && errno == EBADF);
    unsigned sum = 0, expected = 0;
    for (unsigned i = 0; i < 1024; i++) {
        memset(buf, i, sizeof buf);
        expected += (unsigned char)i * sizeof buf;
        assert(write(fd, buf, sizeof buf) == sizeof buf);
    }
    for (unsigned i = 0; i < 1024; i++) {
        assert(pread(fd, buf, sizeof buf, i * sizeof buf) == sizeof buf);
        for (unsigned j = 0; j < sizeof buf; j++)
            sum += buf[j];
    }
    assert(sum == expected);
    assert(!fstatfs(fd, &st) && st.f_bfree == 16384);
    assert(lseek(fd, 128L*1024*1024-1, SEEK_SET) > 0);
    assert(write(fd, "x", 1) == 1);
    assert(write(fd, "y", 1) == -1 && errno == ENOSPC);
    assert(!statfs("/tmp/file", &st) && !st.f_bavail);
    assert(!ftruncate(fd, 8192));
    assert(pwrite(fd, "abcd", 4, 4094) == 4);
    assert(pread(fd, buf, 4, 4094) == 4 && !memcmp(buf, "abcd", 4));
    assert(pwrite(fd, "a", 1, 4096) == 1);
    assert(pread(fd, buf, 1, 4096) == 1 && *buf == 'a');
    assert(!ftruncate(fd, 4097) && !ftruncate(fd, 9000));
    assert(pread(fd, buf, 4903, 4097) == 4903);
    for (int i = 0; i < 4903; i++) assert(!buf[i]);
    assert(!unlink("/tmp/file") && !fsync(fd) && !fdatasync(fd));
    assert(pread(fd, buf, 1, 4096) == 1 && *buf == 'a');
    assert(!close(fd) && syscall(10000) == before);
    assert(!statfs("/tmp", &st) && st.f_bavail == 32768);
    assert(!umount("/tmp"));
    puts("capacity ok");
}
