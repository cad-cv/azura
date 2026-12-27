// O_DIRECT on ext4 files: alignment rules, writes that reach the device before
// they return and the same bytes through the page cache.
#include "cred.h"
#include <stdlib.h>
#include <sys/uio.h>

static _Alignas(4096) char data[65536], got[65536];

static long written(void) // sectors, from /proc/diskstats
{
    static char line[256];
    long value = -1;
    FILE *f = fopen("/proc/diskstats", "r");
    CHECK(f && fgets(line, sizeof line, f));
    CHECK(sscanf(line, "%*d %*d vda %*d %*d %*d %*d %*d %*d %ld", &value) == 1 && !fclose(f));
    return value;
}

int main(void)
{
    CHECK(!mkdir("/mnt", 0755) && !mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    for (unsigned i = 0; i < sizeof data; i++)
        data[i] = i * 13 + i / 4096;
    int fd = open("/mnt/direct", O_CREAT | O_RDWR | O_DIRECT, 0600), plain = open("/mnt/direct", O_RDWR);
    CHECK(fd >= 0 && plain >= 0 && (fcntl(fd, F_GETFL) & O_DIRECT));
    DENY(write(fd, data + 1, 4096), EINVAL);
    DENY(write(fd, data, 100), EINVAL);
    DENY(pwrite(fd, data, 4096, 100), EINVAL);
    long before = written();
    CHECK(write(fd, data, sizeof data) == sizeof data && written() - before >= 128);
    before = written();
    CHECK(pwrite(fd, data + 512, 512, 1024) == 512 && written() - before >= 8);
    memcpy(data + 1024, data + 512, 512);
    CHECK(pread(fd, got, sizeof got, 0) == sizeof got && !memcmp(got, data, sizeof data));
    CHECK(pwrite(plain, "cached", 6, 8192) == 6 && pread(fd, got, 512, 8192) == 512 && !memcmp(got, "cached", 6));
    struct iovec v[2] = {{data, 4096}, {data + 8192, 512}}, bad[2] = {{data, 4096}, {data + 1, 512}};
    CHECK(pwritev(fd, v, 2, 4096) == 4608 && pread(plain, got, 4608, 4096) == 4608 && !memcmp(got + 4096, data + 8192, 512));
    CHECK(preadv(fd, bad, 2, 0) <= 4096);
    // dd drops the flag for the last short block.
    CHECK(!fcntl(fd, F_SETFL, 0) && pwrite(fd, "end", 3, sizeof data) == 3 && !fcntl(fd, F_SETFL, O_DIRECT));
    CHECK(pread(fd, got, 4096, sizeof data) == 3 && !memcmp(got, "end", 3) && !fsync(fd));
    CHECK(!close(fd) && !close(plain) && !umount("/mnt"));
    fd = open("/dev/vda", O_RDWR | O_DIRECT);
    CHECK(fd >= 0 && pread(fd, got, 4096, 0) == 4096);
    DENY(pread(fd, got, 100, 0), EINVAL);
    before = written();
    CHECK(pwrite(fd, got, 4096, 0) == 4096 && written() - before == 8 && !close(fd) && !rmdir("/mnt"));
    puts("direct ok");
    return 0;
}
