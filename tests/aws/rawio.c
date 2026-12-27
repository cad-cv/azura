// Writes a pattern to a block device or file and reads it back:
// rawio device MiB offset-in-MiB [check]. Prints the speed of both ways.
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MIB (1 << 20)
static uint64_t buffer[MIB / 8];

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static int fail(const char *what)
{
    perror(what);
    return 1;
}

int main(int argc, char **argv)
{
    if (argc < 4)
        return 2;
    int fd = open(argv[1], O_RDWR | O_CREAT, 0644);
    uint64_t count = strtoull(argv[2], NULL, 0), first = strtoull(argv[3], NULL, 0);
    if (fd < 0)
        return fail("open");
    double start = now();
    for (uint64_t i = first; argc < 5 && i < first + count; i++) {
        for (uint64_t k = 0; k < MIB / 8; k++)
            buffer[k] = (i * MIB + k * 8) * 0x9e3779b97f4a7c15;
        if (pwrite(fd, buffer, MIB, i * MIB) != MIB)
            return fail("write");
    }
    if (fsync(fd))
        return fail("fsync");
    double middle = now();
    for (uint64_t i = first; i < first + count; i++) {
        if (pread(fd, buffer, MIB, i * MIB) != MIB)
            return fail("read");
        for (uint64_t k = 0; k < MIB / 8; k++)
            if (buffer[k] != (i * MIB + k * 8) * 0x9e3779b97f4a7c15) {
                printf("rawio: wrong data at %llu\n", (unsigned long long)(i * MIB + k * 8));
                return 1;
            }
    }
    printf("rawio ok, write %.0f MB/s, read %.0f MB/s\n", count * MIB / 1e6 / (middle - start), count * MIB / 1e6 / (now() - middle));
    return close(fd) ? fail("close") : 0;
}
