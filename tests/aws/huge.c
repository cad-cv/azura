// Work on huge files inside of the guest, for tests/aws/storage.py.
// huge reserve FILE GiB, huge cut FILE GiB, and huge comb FILE BLOCKS [check],
// which writes numbered blocks and takes every second one away again.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(x)                                                  \
    do {                                                          \
        if (!(x)) {                                               \
            printf("huge.c line %d errno %d\n", __LINE__, errno); \
            return 1;                                             \
        }                                                         \
    } while (0)

int main(int argc, char **argv)
{
    CHECK(argc > 3);
    long count = atol(argv[3]);
    int fd = open(argv[2], O_RDWR | O_CREAT, 0644);
    CHECK(fd >= 0);
    if (!strcmp(argv[1], "reserve"))
        CHECK(!fallocate(fd, 0, 0, count << 30));
    else if (!strcmp(argv[1], "cut"))
        CHECK(!ftruncate(fd, count << 30));
    else {
        static long block[512], zero[512];
        if (argc == 4) {
            for (long i = 0; i < count; i++) {
                for (int j = 0; j < 512; j++)
                    block[j] = i * 1000003 + j;
                CHECK(pwrite(fd, block, 4096, i * 4096) == 4096);
            }
            // Not in order, so that the nodes of the tree split and join in the middle.
            for (long i = 0; i < count / 2; i++)
                CHECK(!fallocate(fd, 3, (i * 7919 % (count / 2) * 2 + 1) * 4096, 4096));
        }
        for (long i = 0; i < count; i++) {
            CHECK(pread(fd, block, 4096, i * 4096) == 4096);
            if (i % 2 && i < count / 2 * 2)
                CHECK(!memcmp(block, zero, 4096));
            else
                for (int j = 0; j < 512; j++)
                    CHECK(block[j] == i * 1000003 + j);
        }
    }
    CHECK(!fsync(fd) && !close(fd));
    puts("huge ok");
    return 0;
}
