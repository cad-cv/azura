// A read that has to wait for its second block when saving the access time needs
// the disk as well. The task was put on the wait queue twice, which tied it into
// a loop and hung the kernel. Memory for the inode's block goes first.
#include "cred.h"
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>

#define PAGE 4096
#define BIG 48 // MiB, more than the cache holds
#define LEN (PAGE + 963)
static char block[1 << 20], buf[8 * PAGE];
static const char *const names[] = {"read", "pread", "readv", "preadv"};

static void fill(const char *name, int count, size_t len)
{
    int fd = open(name, O_CREAT | O_WRONLY, 0600);
    CHECK(fd >= 0);
    for (int i = 0; i < count; i++)
        CHECK(write(fd, block, len) == (ssize_t)len);
    CHECK(!close(fd));
}

static long get(int fd, int how)
{
    struct iovec v = {buf, LEN};
    return how == 0 ? read(fd, buf, LEN) : how == 1 ? pread(fd, buf, LEN, 0) :
           how == 2 ? readv(fd, &v, 1) : preadv(fd, &v, 1, 0);
}

int main(void)
{
    CHECK(!mkdir("/mnt", 0755) && !mount("/dev/vda", "/mnt", "ext4", 0, NULL) && !chdir("/mnt"));
    fill("big", BIG, sizeof block);
    for (size_t i = 0; i < sizeof buf; i++)
        block[i] = i / PAGE + 1;
    for (int how = 0; how < 4; how++)
        fill(names[how], 1, sizeof buf);
    CHECK(!chdir("/") && !umount("/mnt") && !mount("/dev/vda", "/mnt", "ext4", 0, NULL) && !chdir("/mnt"));
    int big = open("big", O_RDONLY | O_NOATIME);
    CHECK(big >= 0);
    for (int how = 0; how < 4; how++) {
        struct stat a, b;
        int fd = open(names[how], O_RDONLY), quiet = open(names[how], O_RDONLY | O_NOATIME);
        CHECK(fd >= 0 && quiet >= 0 && !fstat(fd, &a));
        // Backwards, since readahead at its end also fetches the files behind it.
        for (int i = BIG; i--;)
            CHECK(pread(big, block, sizeof block, (long)i << 20) == sizeof block);
        // Only the first block, the jump keeps readahead away from the second.
        CHECK(pread(quiet, buf, 1, 5 * PAGE) == 1 && pread(quiet, buf, 1, 0) == 1);
        memset(buf, 0, sizeof buf);
        long n = get(fd, how);
        // Vectors may end at a block that is not there yet.
        CHECK(n == LEN || (how >= 2 && n == PAGE));
        for (long i = 0; i < n; i++)
            CHECK(buf[i] == i / PAGE + 1);
        CHECK(!fstat(fd, &b) && (b.st_atim.tv_sec > a.st_atim.tv_sec ||
              (b.st_atim.tv_sec == a.st_atim.tv_sec && b.st_atim.tv_nsec > a.st_atim.tv_nsec)));
        CHECK(!close(fd) && !close(quiet));
    }
    CHECK(!close(big) && !chdir("/") && !umount("/mnt") && !rmdir("/mnt"));
    puts("atime ok");
    return 0;
}
