// The generated tree of /sys on a private mount: files, links, listing,
// partial reads, read-only errors and unmounting.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("sysfs line %d errno %d\n", __LINE__, errno); return 1; } } while (0)
static char buf[256];
static char *text(const char *path)
{
    int fd = open(path, O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, buf, sizeof buf - 1);
    buf[n < 0 ? 0 : n] = 0;
    close(fd);
    return buf;
}

int main(void)
{
    long pages = 0;
    for (int round = 0; round < 3; round++) {
        CHECK(!mkdir("/tmp/sys", 0755) && !mount("sysfs", "/tmp/sys", "sysfs", 0, NULL));
        CHECK(!chdir("/tmp/sys"));
        struct statfs fs;
        CHECK(!statfs(".", &fs) && fs.f_type == 0x62656572);
        CHECK(strstr(text("/proc/mounts"), "sysfs /tmp/sys sysfs ro") || strlen(buf) == sizeof buf - 1);
        char expected[16];
        long cpus = sysconf(_SC_NPROCESSORS_ONLN);
        snprintf(expected, sizeof expected, cpus > 1 ? "0-%ld\n" : "%ld\n", cpus - 1);
        CHECK(!strcmp(text("devices/system/cpu/online"), expected));
        CHECK(!strcmp(text("devices/system/cpu/cpu0/topology/core_id"), "0\n"));
        struct stat st;
        CHECK(!stat("devices/system/cpu/online", &st) && S_ISREG(st.st_mode) && (st.st_mode & 0777) == 0444 && st.st_size == 4096);
        int fd = open("devices/system/cpu/kernel_max", O_RDONLY);
        CHECK(pread(fd, buf, 1, 0) == 1 && *buf == '7' && read(fd, buf, 9) == 2 && !read(fd, buf, 9));
        CHECK(read(fd, (void *)8, 1) == 0 && pread(fd, (void *)8, 1, 0) < 0 && errno == EFAULT);
        close(fd);
        CHECK(open("devices/system/cpu/online", O_WRONLY) < 0 && errno == EROFS);
        CHECK(open("new", O_CREAT | O_WRONLY, 0644) < 0 && errno == EROFS);
        CHECK(mkdir("new", 0755) < 0 && errno == EROFS && unlink("devices/system/cpu/online") < 0 && errno == EROFS);
        CHECK(rmdir("fs/cgroup") < 0 && errno == EROFS);
        CHECK(chmod("block", 0700) < 0 && errno == EROFS && access("block", W_OK) < 0 && errno == EROFS);
        DIR *d = opendir("class");
        int seen = 0;
        for (struct dirent *e; (e = readdir(d));)
            seen |= !strcmp(e->d_name, "net") ? 1 : !strcmp(e->d_name, "block") ? 2 : 0;
        closedir(d);
        CHECK(seen == 3);
        CHECK(!mount("tmpfs", "fs/cgroup", "tmpfs", 0, NULL) && !umount("fs/cgroup"));
        CHECK(umount("/tmp/sys") < 0 && errno == EBUSY);
        CHECK(!chdir("/") && !umount("/tmp/sys") && !rmdir("/tmp/sys"));
        if (round == 1)
            pages = syscall(10000);
    }
    CHECK(syscall(10000) == pages);
    puts("sysfs ok");
    return 0;
}
