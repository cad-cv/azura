// Without virtio-blk a USB disk carries the ext4 volume. The host checks the
// image afterwards. Unplugging must fail I/O instead of hanging it.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

static char buf[65536];

static void mark(const char *s)
{
    puts(s);
    fflush(stdout);
}

int main(void)
{
    assert(!mkdir("/tmp/usb", 0755) && !mount("/dev/sda", "/tmp/usb", "ext4", 0, NULL));
    FILE *mounts = fopen("/proc/mounts", "r");
    char line[256];
    int seen = 0;
    while (fgets(line, sizeof line, mounts))
        seen |= !strncmp(line, "/dev/sda /tmp/usb ext4 rw", 25);
    assert(seen && !fclose(mounts));
    int fd = open("/tmp/usb/hello", O_RDONLY);
    assert(fd >= 0 && read(fd, buf, sizeof buf) == 5 && !memcmp(buf, "world", 5) && !close(fd));
    fd = open("/tmp/usb/big", O_RDWR | O_CREAT, 0644);
    for (int i = 0; i < 320; i++) {
        memset(buf, i, sizeof buf);
        assert(write(fd, buf, sizeof buf) == sizeof buf);
    }
    assert(!fsync(fd));
    for (int i = 0; i < 320; i++) {
        assert(pread(fd, buf, sizeof buf, i * 65536L) == sizeof buf);
        for (unsigned k = 0; k < sizeof buf; k++)
            assert(buf[k] == (char)i);
    }
    assert(!close(fd) && !umount("/tmp/usb"));
    mark("unplug ready");
    while (!access("/dev/sda", F_OK))
        usleep(10000);
    assert(mount("/dev/sda", "/tmp/usb", "ext4", 0, NULL) < 0 && errno == ENOENT);
    mark("plug ready");
    while (access("/dev/sda", F_OK))
        usleep(10000);
    assert(!mount("/dev/sda", "/tmp/usb", "ext4", 0, NULL));
    fd = open("/tmp/usb/big", O_RDONLY);
    assert(fd >= 0 && pread(fd, buf, 1, 65536 * 200L) == 1 && buf[0] == (char)200);
    assert(!close(fd) && !umount("/tmp/usb"));
    assert(!rmdir("/tmp/usb"));
    mark("usbvolume ok");
}
