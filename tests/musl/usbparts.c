// Raw USB partitions from a DOS table: nodes, bounds, owners, /sys, inotify and
// what epoll, sendfile and io_uring say to them. The image has invalid entries.
#include "uring.h"
#include <assert.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>

static char buf[70000];

static void mark(const char *s)
{
    puts(s);
    fflush(stdout);
}

static uint32_t word(long at) // written by the host
{
    return at / 4 * 2654435761u;
}

static const char *text(const char *path)
{
    int fd = open(path, O_RDONLY);
    assert(fd >= 0);
    long n = read(fd, buf, sizeof buf - 1);
    assert(n >= 0 && !close(fd));
    buf[n] = 0;
    return buf;
}

static void await(int watch, unsigned mask, const char *name)
{
    for (;;) {
        _Alignas(struct inotify_event) char event[4096];
        long n = read(watch, event, sizeof event);
        assert(n > 0);
        for (long i = 0; i < n;) {
            struct inotify_event *e = (void *)(event + i);
            if ((e->mask & mask) && !strcmp(e->name, name))
                return;
            i += sizeof *e + e->len;
        }
    }
}

int main(void)
{
    struct stat st;
    unsigned long size;
    assert(!stat("/dev/sda", &st) && st.st_gid == 6 && (st.st_mode & 0777) == 0660);
    assert(!stat("/dev/sda2", &st) && S_ISBLK(st.st_mode) && st.st_rdev == makedev(8, 2));
    assert(access("/dev/sda3", F_OK) && access("/dev/sda4", F_OK));
    if (!fork()) {
        assert(!setgid(1000) && !setuid(1000));
        assert(open("/dev/sda1", O_RDONLY) < 0 && errno == EACCES);
        _exit(0);
    }
    int status, first = open("/dev/sda1", O_RDWR), two = open("/dev/sda2", O_RDWR);
    assert(wait(&status) > 0 && !status && first >= 0 && two >= 0);
    assert(!ioctl(first, 0x80081272, &size) && size == 4096 * 512);
    assert(!ioctl(two, 0x80081272, &size) && size == 101 * 512 && lseek(two, 0, SEEK_END) == (long)size);

    // The second one starts in the middle of a chunk and has an odd length.
    long start = 8193 * 512;
    assert(pread(two, buf, sizeof buf, 0) == (long)size);
    for (unsigned long i = 0; i < size; i += 4)
        assert(!memcmp(buf + i, &(uint32_t){word(start + i)}, 4));
    assert(!pread(two, buf, 1, size) && pwrite(two, buf, 1, size) < 0 && errno == ENOSPC);
    memset(buf, 7, 600);
    assert(pwrite(two, buf, 600, size - 100) == 100 && !fsync(two));
    int whole = open("/dev/sda", O_RDONLY);
    assert(pread(whole, buf, 200, start + size - 100) == 200 && buf[99] == 7);
    assert(!memcmp(buf + 100, &(uint32_t){word(start + size)}, 4));

    assert(!mkdir("/tmp/sys", 0755) && !mount("sysfs", "/tmp/sys", "sysfs", 0, NULL));
    assert(!strcmp(text("/tmp/sys/block/sda/size"), "32768\n"));
    assert(!strcmp(text("/tmp/sys/class/block/sda2/start"), "8193\n"));
    assert(!strcmp(text("/tmp/sys/dev/block/8:2/size"), "101\n"));
    assert(strstr(text("/tmp/sys/block/sda/sda1/uevent"), "DEVNAME=sda1\nDEVTYPE=partition"));

    int ep = epoll_create1(0), null = open("/dev/null", O_WRONLY);
    struct epoll_event event = {.events = EPOLLIN};
    assert(epoll_ctl(ep, EPOLL_CTL_ADD, first, &event) < 0 && errno == EPERM);
    assert(sendfile(null, first, NULL, 512) < 0 && errno == EINVAL);
    assert(mmap(NULL, 4096, PROT_READ, MAP_SHARED, first, 0) == MAP_FAILED && errno == ENODEV);
    struct ring r;
    assert(!ring_open(&r, 4, 0, 0));
    assert(one(&r, (struct sqe){.op = 22, .fd = first, .addr = (uintptr_t)buf, .len = 512}) == -EOPNOTSUPP);
    ring_close(&r);

    int watch = inotify_init1(0), uevent = open("/tmp/sys/block/sda/uevent", O_RDONLY);
    assert(inotify_add_watch(watch, "/dev", IN_CREATE | IN_DELETE) > 0 && uevent >= 0);
    mark("unplug ready");
    await(watch, IN_DELETE, "sda2");
    assert(pread(two, buf, 1, 0) < 0 && errno == EIO && fsync(first) < 0 && errno == EIO);
    assert(access("/tmp/sys/block/sda", F_OK) && access("/tmp/sys/class/block/sda1", F_OK));
    assert(access("/tmp/sys/dev/block/8:1", F_OK));
    mark("plug ready");
    await(watch, IN_CREATE, "sda2");
    assert(!access("/tmp/sys/dev/block/8:1", F_OK) && read(uevent, buf, 5) == 5);
    assert(pread(two, buf, 1, 0) < 0 && errno == EIO && open("/dev/sda2", O_RDWR) >= 0);
    assert(!close(uevent) && !umount("/tmp/sys") && !rmdir("/tmp/sys"));
    mark("usbparts ok");
}
