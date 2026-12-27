// Exercise fbdev mode, sharing and lifetime. Pause at two UART markers
// so the runner can check the actual QEMU display via screendump.
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
static void run(const char *path)
{
    int child = fork(), status;
    assert(child >= 0);
    if (!child) {
        execl(path, path, "-c",
              "echo TOP; echo HI; i=2; while [ $i -lt 96 ]; do echo; i=$((i+1)); done", NULL);
        _exit(127);
    }
    assert(waitpid(child, &status, 0) == child && !status);
}
static void snapshot(const char *label)
{
    puts(label);
    fflush(stdout);
    char c;
    assert(read(0, &c, 1) == 1 && c == '\n');
}
int main(void)
{
    int fd = open("/dev/fb0", O_RDWR);
    assert(fd >= 3);
    unsigned v[40], f[20];
    assert(!ioctl(fd, 0x4600, v) && v[0] == 1024 && v[1] == 768 && v[6] == 32 && v[8] == 16);
    assert(!ioctl(fd, 0x4602, f) && f[6] == 3145728 && f[12] == 4096);
    assert(!ioctl(fd, 0x4601, v));
    v[0]++;
    assert(ioctl(fd, 0x4601, v) < 0 && errno == EINVAL);
    assert(!ioctl(fd, 0x4606, v) && !ioctl(fd, 0x4611, 0));
    assert(mmap(NULL, 4096, 3, MAP_PRIVATE, fd, 0) == MAP_FAILED && errno == EINVAL);
    run("/bin/fbdemo");
    long before = syscall(10000);
    volatile uint32_t *p = mmap(NULL, 3145728, 3, MAP_SHARED, fd, 0);
    assert(p != MAP_FAILED && p[120] == 0xff0000 && p[130] == 0xff00 && p[300] == 255);
    assert(p[600 * 1024 + 512] == 0x808080 && p[1] == 0xffffff);
    int child = fork(), status;
    assert(child >= 0);
    if (!child) {
        p[1024] = 0x123456;
        _exit(0);
    }
    assert(waitpid(child, &status, 0) == child && !status && p[1024] == 0x123456);
    unsigned pixel = 0xabcdef;
    assert(lseek(fd, -4, SEEK_END) == 3145724 && write(fd, &pixel, 4) == 4 && p[786431] == pixel);
    assert(lseek(fd, 4096, SEEK_SET) == 4096 && read(fd, &pixel, 4) == 4 && pixel == 0x123456);
    assert(!munmap((void *)p, 3145728) && syscall(10000) == before);
    volatile uint32_t *alias = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 4096);
    assert(alias != MAP_FAILED && *alias == 0x123456);
    assert(!close(fd) && !mprotect((void *)alias, 4096, 3));
    // Such pages are there from the start and stay. Nothing could bring them back.
    volatile uint32_t *q = mmap(NULL, 8192, 3, MAP_SHARED, open("/dev/fb0", O_RDWR), 4096);
    unsigned char in[2];
    assert(q != MAP_FAILED && !close(fd) && !mincore((void *)q, 8192, in) && in[0] && in[1]);
    assert(madvise((void *)q, 4096, MADV_DONTNEED) < 0 && errno == EINVAL);
    assert(!mprotect((void *)q, 8192, PROT_NONE) && !mprotect((void *)q, 8192, 3) && q[0] == 0x123456);
    assert(mremap((void *)q, 8192, 12288, MREMAP_MAYMOVE) == MAP_FAILED && errno == EFAULT);
    volatile uint32_t *to = mmap(NULL, 8192, 0, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(mremap((void *)q, 8192, 8192, MREMAP_MAYMOVE | MREMAP_FIXED, to) == to && to[0] == 0x123456);
    assert(!munmap((void *)to, 8192));
    alias[1] = 0xfedcba;
    assert(!munmap((void *)alias, 4096) && syscall(10000) >= before); // close may empty a heap page
    snapshot("bars ready");
    run("/bin/fbterm-lite");
    snapshot("text ready");
    puts("display ok");
}
