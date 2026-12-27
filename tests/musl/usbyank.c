// The ext4 volume on a GPT partition, unplugged in the middle of writing. All
// waiting system calls must end with EIO, and the disk comes back as a raw one.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static char buf[1 << 16];

// An aborted journal makes the volume read-only.
static int lost(void)
{
#ifdef JOURNAL
    if (errno == EROFS)
        return 1;
#endif
    return errno == EIO;
}

static void mark(const char *s)
{
    puts(s);
    fflush(stdout);
}

// Four of these keep requests in flight, with fsync and without.
static void work(int id, int started)
{
    char name[] = "/tmp/usb/file0";
    name[13] += id;
    int fd = open(name, O_RDWR | O_CREAT, 0644);
    if (fd < 0) {
        assert(lost());
        _exit(0);
    }
    memset(buf, id, sizeof buf);
    for (unsigned i = 0;; i++) {
        long n = pwrite(fd, buf, sizeof buf, (i % 64) * sizeof buf);
        if (n < 0 || ((id & 1) && fsync(fd) < 0) || (i % 64 == 63 && ftruncate(fd, 0) < 0)) {
            assert(lost());
            _exit(0);
        }
        if (!i)
            assert(write(started, "x", 1) == 1);
    }
}

int main(void)
{
    int ready[2];
    assert(!pipe(ready));
    assert(access("/dev/sda", F_OK) && !mkdir("/tmp/usb", 0755));
    assert(!mount("/dev/sda1", "/tmp/usb", "ext4", 0, NULL));
    int fd = open("/tmp/usb/hello", O_RDONLY);
    assert(fd >= 0 && read(fd, buf, sizeof buf) == 5 && !memcmp(buf, "world", 5) && !close(fd));
    fd = open("/tmp/usb/kept", O_RDWR | O_CREAT, 0644);
    assert(fd >= 0 && write(fd, "kept", 4) == 4 && !fsync(fd) && !close(fd));
    for (int i = 0; i < 4; i++)
        if (!fork())
            work(i, ready[1]);
    for (int i = 0; i < 4;)
        i += read(ready[0], buf, 4);
    alarm(20);
    mark("unplug ready");
    for (int i = 0, status; i < 4; i++)
        assert(wait(&status) > 0 && !status);
    assert(access("/dev/sda1", F_OK) && errno == ENOENT);
    fd = open("/tmp/usb/new", O_RDWR | O_CREAT, 0644);
    assert(fd < 0 || fsync(fd) < 0);
    mark("plug ready");
    while ((fd = open("/dev/sda1", O_RDONLY)) < 0)
        usleep(10000);
    assert(pread(fd, buf, 4096, 0) == 4096 && buf[1080] == 0x53 && buf[1081] == (char)0xef);
    fd = open("/dev/sda", O_RDONLY);
    assert(pread(fd, buf, 512, 512) == 512 && !memcmp(buf, "EFI PART", 8));
    assert(!chdir("/") && !umount("/tmp/usb") && !rmdir("/tmp/usb"));

    // Now that nothing is mounted it carries the volume again.
    mark("unplug again");
    while (!access("/dev/sda", F_OK))
        usleep(10000);
    mark("plug again");
    while (access("/dev/sda1", F_OK))
        usleep(10000);
#ifdef JOURNAL
    memset(buf, 'p', sizeof buf);
    assert(!mount("/dev/sda1", "/tmp", "ext4", 0, NULL) && (fd = open("/tmp/plain", O_RDWR | O_CREAT, 0644)) >= 0);
    assert(write(fd, buf, sizeof buf) == sizeof buf && !close(fd) && !umount("/tmp"));
    assert(!mount("/dev/sda1", "/tmp", "ext4", 1, NULL) && (fd = open("/tmp/plain", O_RDONLY)) >= 0);
    memset(buf, 0, sizeof buf);
    assert(read(fd, buf, sizeof buf) == sizeof buf && buf[0] == 'p' && !memcmp(buf, buf + 1, sizeof buf - 1));
    assert(!close(fd) && !umount("/tmp"));
#else
    assert(access("/dev/sda", F_OK) && !mount("/dev/sda1", "/tmp", "ext4", 1, NULL) && !umount("/tmp"));
#endif
    mark("usbyank ok");
}
