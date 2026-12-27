// Data that nobody syncs must reach the disk within a few seconds. The first
// boot writes and waits, tests/disk.py kills it, the second boot looks.
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

enum { SIZE = 300000 };

int main(void)
{
    static unsigned char data[SIZE], got[SIZE];
    for (int i = 0; i < SIZE; i++)
        data[i] = i * 31 + i / 997;
    assert(!mkdir("/mnt", 0755));
    assert(!mount("/dev/vda", "/mnt", "ext4", MS_RDONLY, NULL));
    int fd = open("/mnt/dir/flushed", O_RDONLY);
    if (fd < 0) {
        assert(!mount(NULL, "/mnt", NULL, MS_REMOUNT, NULL));
        assert(!mkdir("/mnt/dir", 0700));
        fd = open("/mnt/dir/flushed", O_RDWR | O_CREAT, 0600);
        assert(fd >= 0 && write(fd, data, SIZE) == SIZE);
        puts("written");
        fflush(stdout);
        for (;;)
            pause();
    }
    struct stat st;
    assert(!fstat(fd, &st) && st.st_size == SIZE);
    assert(read(fd, got, SIZE) == SIZE && !memcmp(got, data, SIZE));
    puts("survived");
    assert(!close(fd) && !umount("/mnt") && !rmdir("/mnt"));
    return 0;
}
