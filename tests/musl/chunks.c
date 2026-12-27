// The kernel harness leaves alternating 6 MiB holes in the heap.
// Verify every byte and recover data, indexes and namespace pages.
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>
static unsigned char data[65536];

int main(void)
{
    long before = syscall(10000);
    int fd = open("/tmp/big", O_CREAT | O_RDWR, 0600);
    assert(fd >= 0);
    for (int pass = 0; pass < 2; pass++) {
        assert(lseek(fd, 0, SEEK_SET) == 0);
        unsigned seed = 123;
        for (int i = 0; i < 256; i++) {
            if (pass)
                assert(read(fd, data, sizeof data) == sizeof data);
            for (unsigned j = 0; j < sizeof data; j++) {
                seed = seed * 1664525 + 1013904223;
                if (pass)
                    assert(data[j] == seed >> 24);
                else
                    data[j] = seed >> 24;
            }
            if (!pass)
                assert(write(fd, data, sizeof data) == sizeof data);
        }
    }
    assert(!close(fd) && !unlink("/tmp/big") && syscall(10000) == before);
    puts("chunks ok");
}
