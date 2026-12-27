// Punched, zeroed and reserved ranges, SEEK_DATA and SEEK_HOLE. Random
// operations run against a copy in memory, seen through read and mappings.
#include "cred.h"
#include <stdlib.h>
#include <sys/mman.h>

#define SIZE (64 * 4096)
static unsigned char want[SIZE], got[SIZE];
static size_t size;

static long blocks_of(int fd)
{
    struct stat st;
    CHECK(!fstat(fd, &st));
    return st.st_blocks / 8;
}

// Data and holes must alternate, and every hole must read as zeros.
static void walk(int fd)
{
    for (off_t at = 0; at < (off_t)size;) {
        off_t data = lseek(fd, at, SEEK_DATA);
        if (data < 0) {
            CHECK(errno == ENXIO);
            data = size;
        }
        CHECK(data >= at && data <= (off_t)size);
        for (off_t i = at; i < data; i++)
            CHECK(!want[i]);
        if (data == (off_t)size)
            break;
        at = lseek(fd, data, SEEK_HOLE);
        CHECK(at > data && at <= (off_t)size && lseek(fd, data, SEEK_DATA) == data);
    }
    DENY(lseek(fd, size, SEEK_DATA), ENXIO);
    DENY(lseek(fd, size, SEEK_HOLE), ENXIO);
}

static void compare(int fd)
{
    CHECK(pread(fd, got, SIZE, 0) == (ssize_t)size && !memcmp(got, want, size));
    walk(fd);
}

static void fuzz(int fd, unsigned char *map, unsigned char *private)
{
    for (unsigned i = 0; i < 1500; i++) {
        size_t pos = rand() % SIZE, len = 1 + rand() % (rand() % 4 ? 9000 : SIZE);
        if (rand() % 3 == 0)
            pos &= ~4095u, len = (len + 4095) & ~4095u;
        if (len > SIZE - pos)
            len = SIZE - pos;
        size_t end = pos + len;
        switch (rand() % 6) {
        case 0:
            memset(got, i | 1, len);
            CHECK(pwrite(fd, got, len, pos) == (ssize_t)len);
            memset(want + pos, i | 1, len);
            size = end > size ? end : size;
            break;
        case 1:
            CHECK(!fallocate(fd, 3, pos, len));
            memset(want + pos, 0, len);
            break;
        case 2:
            CHECK(!fallocate(fd, 0x10, pos, len));
            memset(want + pos, 0, len);
            size = end > size ? end : size;
            break;
        case 3:
            CHECK(!fallocate(fd, 0x11, pos, len));
            memset(want + pos, 0, len);
            break;
        case 4:
            CHECK(!ftruncate(fd, pos));
            memset(want + pos, 0, SIZE - pos);
            size = pos;
            break;
        case 5: // through the mapping
            if (pos < size) {
                map[pos] = want[pos] = i;
            }
        }
        if (i % 8 == 0)
            compare(fd);
        for (size_t at = 0; at < size; at += 1021)
            if (map[at] != want[at] || private[at] != want[at]) {
                printf("op %u at %zu size %zu: want %u shared %u private %u\n", i, at, size, want[at], map[at], private[at]);
                exit(1);
            }
    }
}

int main(void)
{
    CHECK(!mkdir("/mnt", 0755) && !mount("/dev/vda", "/mnt", "ext4", 0, NULL) && !chdir("/mnt"));
    int fd = open("plain", O_CREAT | O_RDWR, 0600);
    memset(got, 'x', SIZE);
    CHECK(fd >= 0 && write(fd, got, SIZE) == SIZE && blocks_of(fd) == 64);
    CHECK(lseek(fd, 5, SEEK_DATA) == 5 && lseek(fd, 5, SEEK_HOLE) == SIZE);
    CHECK(!fallocate(fd, 3, 4095, 8194) && blocks_of(fd) == 62); // two whole blocks and one byte on each side
    CHECK(lseek(fd, 0, SEEK_HOLE) == 4096 && lseek(fd, 4096, SEEK_DATA) == 12288 && lseek(fd, 6000, SEEK_HOLE) == 6000);
    CHECK(pread(fd, got, 3, 4094) == 3 && got[0] == 'x' && !got[1] && !got[2]);
    CHECK(pread(fd, got, 3, 12287) == 3 && !got[0] && !got[1] && got[2] == 'x');
    CHECK(!fallocate(fd, 0x10, 0, SIZE) && blocks_of(fd) == 64 && lseek(fd, 0, SEEK_HOLE) == 0);
    CHECK(!fallocate(fd, 3, 0, SIZE) && !blocks_of(fd) && lseek(fd, 0, SEEK_END) == SIZE);
    DENY(fallocate(fd, 2, 0, 4096), EOPNOTSUPP);
    DENY(fallocate(fd, 8, 0, 4096), EOPNOTSUPP);
    DENY(fallocate(fd, 3, 0, 0), EINVAL);
    // Far apart, so that a scan block by block would take too long.
    CHECK(pwrite(fd, "far", 3, 3L << 40) == 3 && lseek(fd, 0, SEEK_DATA) == 3L << 40);
    CHECK(lseek(fd, 3L << 40, SEEK_HOLE) == (3L << 40) + 3 && !close(fd) && !unlink("plain"));

    fd = open("fuzz", O_CREAT | O_RDWR, 0600);
    CHECK(!ftruncate(fd, size = SIZE)); // mappings may not start beyond the end
    unsigned char *map = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    unsigned char *private = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    CHECK(fd >= 0 && map != MAP_FAILED && private != MAP_FAILED);
    fuzz(fd, map, private);
    compare(fd);
    CHECK(!munmap(map, SIZE) && !munmap(private, SIZE) && !close(fd) && !chdir("/"));
    CHECK(!umount("/mnt") && !mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    CHECK((fd = open("/mnt/fuzz", O_RDWR)) >= 0);
    compare(fd);
    CHECK(!close(fd) && !umount("/mnt") && !rmdir("/mnt"));
    puts("range ok");
    return 0;
}
