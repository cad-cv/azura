// Read a host-generated manifest and a linear scan of a real dx directory.
// Exercise sparse 64-bit offsets, shared inodes, symlinks and cache COW.
#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/xattr.h>
#include <unistd.h>

int main(void)
{
    assert(!mkdir("/mnt", 0755));
    assert(!mount("/dev/vda", "/mnt", "ext4", MS_RDONLY, NULL));
    struct statfs fs;
    assert(!statfs("/mnt", &fs) && fs.f_type == 0xef53 && fs.f_bsize == 4096);
    assert(!chdir("/mnt"));
    struct stat a, b;
    assert(!stat("fast", &a) && !stat("hard", &b));
    assert(a.st_ino == b.st_ino && b.st_nlink == 2 && a.st_size == 131072);
    assert(a.st_mtime == 1700000000 && a.st_mtim.tv_nsec == 123456789);
    assert(a.st_uid == 70000 && a.st_gid == 80000 && (a.st_mode & 0777) == 0640);
    assert(open("data", O_RDWR) < 0 && errno == EROFS);
    assert(getxattr("data", "user.x", NULL, 0) == -1 && errno == ENODATA);
    assert(listxattr("data", NULL, 0) == 0);
    assert(setxattr("data", "user.x", "1", 1, 0) == -1 && errno == EROFS);
    assert(removexattr("data", "user.x") == -1 && errno == EROFS);
    assert(open("/dev/vda", O_RDONLY | O_EXCL) < 0 && errno == EBUSY);
    int fd = open("slow", O_RDONLY);
    assert(fd >= 0 && !flock(fd, LOCK_SH));
    static char buf[16384];
    assert(pread(fd, buf, sizeof buf, 4095) == sizeof buf);
    assert(buf[1] == 16 && buf[8193] == 48);
    uint32_t hash = 2166136261;
    ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0)
        for (int i = 0; i < n; i++)
            hash = (hash ^ (unsigned char)buf[i]) * 16777619;
    assert(n == 0);
    char *p = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    char *q = mmap(NULL, 8192, PROT_READ, MAP_SHARED, fd, 0);
    assert(p != MAP_FAILED && q != MAP_FAILED && p[4096] == 16);
    assert(pread(fd, p, 1, 1) == 1 && p[0] == 37 && q[0] == 0);
    p[4096] = 23;
    assert(q[4096] == 16 && !close(fd));
    fd = open("manifest", O_RDONLY);
    n = read(fd, buf, sizeof buf - 1);
    assert(n > 0);
    buf[n] = 0;
    assert(hash == strtoul(buf, NULL, 10) && !close(fd));
    fd = open("sparse", O_RDONLY);
    assert(!fstat(fd, &a) && a.st_size == (5L << 30) + 3 && a.st_blocks < 100);
    assert(pread(fd, buf, 4, 4L << 30) == 4 && !memcmp(buf, "\0\0\0", 4));
    assert(pread(fd, buf, 4, 5L << 30) == 3 && !memcmp(buf, "end", 3));
    assert(!close(fd));
    fd = open("fragmented", O_RDONLY);
    assert(fd >= 0);
    for (long i = 0; i < 700; i++) {
        unsigned char v;
        assert(pread(fd, &v, 1, i * 8192) == 1 && v == i % 255 + 1);
        assert(pread(fd, &v, 1, i * 8192 - (i != 0)) == 1 && v == (i ? 0 : 1));
    }
    size_t span = 699 * 8192 + 1;
    char *large = mmap(NULL, span, PROT_READ, MAP_SHARED, fd, 0);
    assert(large != MAP_FAILED && large[span - 1] == 190 && large[4096] == 0);
    assert(!munmap(large, span));
    assert(!close(fd) && q[4096] == 16 && p[4096] == 23);
    DIR *dir = opendir("many");
    assert(dir);
    int count = 0;
    while (readdir(dir))
        count++;
    assert(count == 10002 && !closedir(dir) && !stat("many/9999", &b));
    assert(!chdir("/") && umount("/mnt") < 0 && errno == EBUSY);
    assert(!munmap(p, 8192) && !munmap(q, 8192));
    assert(!umount("/mnt") && !rmdir("/mnt"));
    return 0;
}
