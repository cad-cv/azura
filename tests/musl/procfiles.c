// Compare live procfs data with mappings, descriptors and allocator counters.
#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static char buf[32768];

static char *data(const char *name)
{
    int fd = open(name, 0);
    assert(fd >= 0);
    int n = read(fd, buf, sizeof buf - 1);
    assert(n > 0 && !close(fd));
    buf[n] = 0;
    return buf;
}

static void mapping(void *p, const char *perm, const char *path)
{
    char *line = strtok(data("/proc/self/maps"), "\n");
    while (line) {
        unsigned long a, b, offset;
        char mode[5];
        assert(sscanf(line, "%lx-%lx %4s %lx", &a, &b, mode, &offset) == 4);
        if (a <= (unsigned long)p && (unsigned long)p < b) {
            assert(perm && !strcmp(mode, perm) && strstr(line, path));
            if (*path == '/')
                assert(offset == 4096);
            return;
        }
        line = strtok(NULL, "\n");
    }
    assert(!perm);
}

static void maps(int fd)
{
    char *a = mmap(NULL, 8192, 3, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    char *b = mmap(NULL, 4096, 3, MAP_SHARED, fd, 4096);
    assert(a != MAP_FAILED && b != MAP_FAILED);
    mapping(a, "rw-p", "");
    mapping(b, "rw-s", "/tmp/file");
    unsigned pages, rss, shared, text, dirty;
    assert(sscanf(data("/proc/self/statm"), "%u %u %u %u 0 %u 0", &pages, &rss, &shared, &text,
                  &dirty) == 5);
    assert(rss && rss < pages && shared < rss && text && dirty >= 16);
    a[0] = b[0] = 1;
    unsigned now;
    assert(sscanf(data("/proc/self/statm"), "%u %u", &pages, &now) == 2 && now == rss + 2);
    assert(!mprotect(a + 4096, 4096, 5));
    mapping(a, "rw-p", "");
    mapping(a + 4096, "r-xp", "");
    assert(!mprotect(a, 4096, PROT_WRITE));
    mapping(a, "-w-p", "");
    assert(!munmap(a, 4096));
    mapping(a, NULL, NULL);
    mapping(a + 4096, "r-xp", "");
    assert(!munmap(a + 4096, 4096) && !munmap(b, 4096));
    mapping(b, NULL, NULL);
    long start = syscall(SYS_brk, 0);
    assert(syscall(SYS_brk, start + 4096) == start + 4096);
    mapping((void *)start, "rw-p", "[heap]");
    assert(syscall(SYS_brk, start) == start);
    mapping((void *)start, NULL, NULL);
    mapping(&fd, "rw-p", "[stack]");
}

static void linkfd(int fd, const char *value)
{
    char name[80];
    sprintf(name, "/proc/self/fd/%d", fd);
    int n = readlink(name, buf, sizeof buf - 1);
    if (!value) {
        assert(n < 0 && errno == ENOENT);
        return;
    }
    assert(n > 0);
    buf[n] = 0;
    if (*value == '/')
        assert(!strcmp(buf, value));
    else
        assert(!strncmp(buf, value, strlen(value)) && buf[n - 1] == ']');
}

static long mem(void)
{
    long total, free;
    assert(sscanf(data("/proc/meminfo"), "MemTotal: %ld kB MemFree: %ld kB", &total, &free) == 2);
    assert(total == 1048576 && labs(free / 4 - syscall(10000)) <= 1);
    return free;
}

int main(void)
{
    int fd = open("/tmp/file", O_RDWR | O_CREAT, 0600);
    assert(fd == 3 && !ftruncate(fd, 8192));
    maps(fd);
    int other = dup(fd);
    assert(other == 4 && lseek(fd, 19, SEEK_SET) == 19);
    linkfd(0, "/dev/console");
    linkfd(fd, "/tmp/file");
    linkfd(other, "/tmp/file");
    unsigned flags;
    long pos;
    assert(sscanf(data("/proc/self/fdinfo/4"), "pos: %ld flags: %o", &pos, &flags) == 2);
    assert(pos == 19 && flags == (unsigned)fcntl(fd, F_GETFL));
    int pair[2];
    assert(!pipe(pair));
    struct stat st, pipe_st;
    assert(pair[0] == 5 && !fstat(pair[0], &pipe_st));
    assert(!stat("/dev/fd/5", &st) && S_ISFIFO(st.st_mode) && st.st_ino == pipe_st.st_ino);
    assert(!lstat("/dev/fd/5", &st) && S_ISLNK(st.st_mode));
    linkfd(pair[0], "anon_inode:[pipe:");
    linkfd(pair[1], "anon_inode:[pipe:");
    assert(!close(other));
    linkfd(other, NULL);
    DIR *dir = opendir("/proc/self/fd");
    assert(dir);
    assert(!close(pair[0]) && !close(pair[1]));
    struct dirent *e;
    while ((e = readdir(dir)))
        assert(atoi(e->d_name) != pair[0]);
    assert(!closedir(dir) && !close(fd) && !unlink("/tmp/file"));
    long before = mem();
    char *p = mmap(NULL, 4096 * 64, 3, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
    assert(p != MAP_FAILED && mem() <= before - 256 && !munmap(p, 4096 * 64));
    assert(mem() == before);
    double a, b, c;
    int run, total, last;
    assert(sscanf(data("/proc/uptime"), "%lf %lf", &a, &b) == 2 && a >= 0);
    assert(sscanf(data("/proc/loadavg"), "%lf %lf %lf %d/%d %d", &a, &b, &c, &run, &total, &last) ==
               6 &&
           run && total >= run);
    assert(strstr(data("/proc/stat"), "cpu ") && strstr(buf, "btime ") &&
           strstr(buf, "procs_running "));
    assert(strstr(data("/proc/version"), "Azura version"));
    assert(strstr(data("/proc/cpuinfo"), "Cortex-A72"));
    assert(strstr(data("/proc/mounts"), " /proc proc "));
    assert(strstr(data("/proc/self/mounts"), " /dev devtmpfs "));
    assert(!strcmp(data("/proc/sys/kernel/hostname"), "virt\n"));
    assert(open("/proc/sys/kernel/hostname", O_WRONLY) < 0 && errno == EROFS);
    assert(!mount(NULL, "/proc/self/fd", "tmpfs", 0, NULL) && access("/proc/self/fd/0", F_OK) < 0);
    assert(!umount("/proc/self/fd") && !access("/proc/self/fd/0", F_OK));
    assert(strstr(data("/proc/filesystems"), "proc") && strstr(data("/proc/filesystems"), "\n\text4\n"));
    assert(strstr(data("/proc/self/limits"), "Max open files"));
    assert(!strcmp(data("/proc/self/comm"), "procfiles\n"));
    assert(!strcmp(data("/proc/sys/kernel/ostype"), "Azura\n"));
    assert(!strcmp(data("/proc/sys/kernel/osrelease"), "0.1\n"));
    assert(strstr(data("/proc/cmdline"), "console="));
    int resolver = open("/proc/net/resolv.conf", O_RDONLY);
    assert(resolver >= 0 && !fstat(resolver, &st) && st.st_size > 0);
    assert(lseek(resolver, 0, SEEK_END) == st.st_size);
    assert(pread(resolver, buf, sizeof buf, 0) == st.st_size && !close(resolver));
    puts("procfiles ok");
}
