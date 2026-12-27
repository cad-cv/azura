// Overflow the dirty cache then verify every word on a second boot.
// Exercise sparse positional writes, append, unwritten splits and metadata.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static void locks(int fd)
{
    struct flock lock = {.l_type = F_WRLCK, .l_len = 4};
    assert(!flock(fd, LOCK_EX) && !fcntl(fd, F_SETLK, &lock));
    int pid = fork();
    assert(pid >= 0);
    if (!pid) {
        int f = open("/mnt/big", O_RDWR);
        assert(f >= 0 && flock(f, LOCK_EX | LOCK_NB) == -1 && errno == EAGAIN);
        assert(fcntl(f, F_SETLK, &lock) == -1 && (errno == EAGAIN || errno == EACCES));
        _exit(0);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid && !status);
}

int main(void)
{
    assert(!mkdir("/mnt", 0755));
    assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    int fd = open("/mnt/big", O_RDWR);
    struct stat st;
    assert(fd >= 0 && !fstat(fd, &st));
    int boot = !!st.st_size;
    printf("boot %d\n", boot);
    static unsigned buf[16384];
    for (unsigned i = 0; i < 576; i++) {
        if (boot)
            assert(read(fd, buf, sizeof buf) == sizeof buf);
        for (unsigned j = 0; j < 16384; j++) {
            unsigned v = (i * 16384 + j) * 3637 + 1;
            if (boot)
                assert(buf[j] == v);
            else
                buf[j] = v;
        }
        if (!boot)
            assert(write(fd, buf, sizeof buf) == sizeof buf);
    }
    off_t high = 5LL << 30;
    if (!boot) {
        locks(fd);
        assert(!fallocate(fd, 1, high - 4096, 12288));
        assert(pwrite(fd, "abc", 3, high + 5) == 3);
        assert(!fcntl(fd, F_SETFL, O_APPEND) && write(fd, "d", 1) == 1);
        assert(!fchmod(fd, 0641) && !fchown(fd, 75000, 90000));
        struct timespec ts[2] = {{1700000000, 12}, {1700000001, 3456}};
        assert(!utimensat(AT_FDCWD, "/mnt/big", ts, 0));
        assert(!fsync(fd));
    }
    assert(!fstat(fd, &st) && st.st_size == high + 9 && st.st_uid == 75000 && st.st_gid == 90000);
    assert((st.st_mode & 0777) == 0641 && st.st_mtim.tv_nsec == 3456 &&
           (boot ? st.st_atim.tv_sec > 1700000001 : st.st_atim.tv_nsec == 12)); // read below
    char c;
    assert(pread(fd, &c, 1, high - 1) == 1 && !c);
    assert(pread(fd, &c, 1, high + 4) == 1 && !c);
    assert(pread(fd, &c, 1, high + 8) == 1 && c == 'd');
    assert(!close(fd) && !umount("/mnt") && !rmdir("/mnt"));
    return 0;
}
