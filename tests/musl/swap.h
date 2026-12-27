// A swap file with the header mkswap writes, and readers for /proc.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE 4096UL
#define RW (PROT_READ | PROT_WRITE)
#define ANON (MAP_PRIVATE | MAP_ANONYMOUS)

__attribute__((unused)) static long available(void) { return syscall(10000); }

__attribute__((unused)) static void make_swap(int fd, unsigned pages)
{
    static char page[PAGE], block[1 << 20];
    unsigned head[3] = {1, pages - 1, 0};
    memcpy(page + 1024, head, sizeof head);
    memcpy(page + 4086, "SWAPSPACE2", 10);
    for (size_t at = 0; at < pages * PAGE; at += sizeof block) {
        size_t n = pages * PAGE - at < sizeof block ? pages * PAGE - at : sizeof block;
        assert(pwrite(fd, block, n, at) == (long)n);
    }
    assert(pwrite(fd, page, PAGE, 0) == PAGE);
}

// The number after a name, in a file of name and value lines.
__attribute__((unused)) static long value(const char *path, const char *name)
{
    static char text[16384];
    int fd = open(path, O_RDONLY);
    assert(fd >= 0);
    long n = 0, more;
    while ((more = read(fd, text + n, sizeof text - 1 - n)) > 0)
        n += more;
    text[n] = 0;
    close(fd);
    char *p = strstr(text, name);
    assert(p);
    return strtol(p + strlen(name) + strspn(p + strlen(name), ": \t"), NULL, 10);
}

__attribute__((unused)) static char *map(size_t pages)
{
    char *p = mmap(NULL, pages * PAGE, RW, ANON, -1, 0);
    assert(p != MAP_FAILED);
    return p;
}

__attribute__((unused)) static void fill(char *p, size_t pages, unsigned seed)
{
    for (size_t i = 0; i < pages; i++)
        for (size_t j = 0; j < PAGE; j += 512)
            *(uint64_t *)(p + i * PAGE + j) = (i * 1000003 + j) ^ seed;
}

__attribute__((unused)) static void check(const char *p, size_t pages, unsigned seed)
{
    for (size_t i = 0; i < pages; i++)
        for (size_t j = 0; j < PAGE; j += 512)
            assert(*(uint64_t *)(p + i * PAGE + j) == ((i * 1000003 + j) ^ seed));
}

__attribute__((unused)) static void out(char *p, size_t pages)
{
    assert(!madvise(p, pages * PAGE, MADV_PAGEOUT));
}

__attribute__((unused)) static long swapped(void) { return value("/proc/self/status", "VmSwap") / 4; }
