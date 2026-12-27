// USB keyboard, tablet and mouse through xHCI, driven over QMP. Checks evdev
// events, key repeat, unplugging a keyboard while it is read, and replugging,
// with what udev sees of it: directories in sysfs and uevent sockets.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

struct event {
    long sec, usec;
    uint16_t type, code;
    int value;
};

static void mark(const char *s)
{
    puts(s);
    fflush(stdout);
}

static int find(const char *want)
{
    for (int i = 0; i < 8; i++) {
        char path[] = "/dev/input/event0", name[64] = "";
        path[16] += i;
        int fd = open(path, O_RDONLY);
        if (fd < 0)
            continue;
        assert(ioctl(fd, 0x80404506, name) > 1);
        if (strstr(name, want))
            return fd;
        close(fd);
    }
    return -1;
}

// Skip repeats, which depend on how long the host held the key.
static struct event next(int fd)
{
    struct event e;
    do
        assert(read(fd, &e, sizeof e) == sizeof e);
    while (!e.type || (e.type == 1 && e.value == 2));
    return e;
}

static void expect(int fd, int type, int code, int value)
{
    struct event e = next(fd);
    if (e.type != type || e.code != code || e.value != value)
        printf("got %u %u %d, not %d %d %d\n", e.type, e.code, e.value, type, code, value);
    assert(e.type == type && e.code == code && e.value == value);
}

struct address { unsigned short family, pad; unsigned pid, groups; };
static struct address from;
static struct ucred sender;
static char message[4096];

static int uevents(unsigned groups)
{
    int fd = socket(16, SOCK_RAW | SOCK_CLOEXEC, 15), on = 1;
    struct address a = {16, 0, 0, groups};
    socklen_t n = sizeof a;
    assert(fd >= 0 && !setsockopt(fd, SOL_SOCKET, SO_PASSCRED, &on, sizeof on));
    assert(!setsockopt(fd, SOL_SOCKET, SO_RCVBUFFORCE, &(int){1 << 20}, 4));
    assert(!bind(fd, (void *)&a, sizeof a));
    assert(!getsockname(fd, (void *)&a, &n) && a.pid && a.groups == groups);
    return fd;
}

static int receive(int fd, int flags)
{
    char control[CMSG_SPACE(sizeof sender)];
    struct iovec v = {message, sizeof message - 1};
    struct msghdr m = {.msg_name = &from, .msg_namelen = sizeof from, .msg_iov = &v, .msg_iovlen = 1,
                       .msg_control = control, .msg_controllen = sizeof control};
    int n = recvmsg(fd, &m, flags);
    if (n < 0)
        return n;
    message[n] = 0;
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    assert(c && c->cmsg_type == SCM_CREDENTIALS);
    memcpy(&sender, CMSG_DATA(c), sizeof sender);
    return n;
}

static int has(int n, const char *line)
{
    for (char *p = message; p < message + n; p += strlen(p) + 1)
        if (!strcmp(p, line))
            return 1;
    return 0;
}

// The next message from the kernel, about the device whose path ends like that.
static void device(int fd, const char *action, const char *end)
{
    int n = receive(fd, 0);
    char line[64];
    assert(n > 0 && !from.pid && from.groups == 1 && !sender.pid && !sender.uid);
    assert(!strncmp(message, action, strlen(action)) && message[strlen(action)] == '@');
    if (strlen(message) < strlen(end) || strcmp(message + strlen(message) - strlen(end), end))
        printf("got %s\n", message);
    assert(!strcmp(message + strlen(message) - strlen(end), end));
    snprintf(line, sizeof line, "ACTION=%s", action);
    assert(has(n, line) && has(n, "SUBSYSTEM=input"));
}

static int put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY), n = write(fd, text, strlen(text)), error = errno;
    close(fd);
    errno = error;
    return n;
}

static void content(const char *path, const char *want)
{
    char text[256] = "";
    int fd = open(path, O_RDONLY);
    assert(fd >= 0 && read(fd, text, sizeof text - 1) > 0);
    close(fd);
    if (!strstr(text, want))
        printf("%s: %s\n", path, text);
    assert(strstr(text, want));
}

static void sysfs(int kernel)
{
    char link[64] = "";
    struct stat s;
    content("/tmp/sys/dev/char/13:64/uevent", "DEVNAME=input/event0");
    content("/tmp/sys/class/input/event0/dev", "13:64");
    content("/tmp/sys/class/input/input0/id/bustype", "0003");
    content("/tmp/sys/class/input/event0/device/capabilities/ev", "3");
    assert(readlink("/tmp/sys/class/input/input0/subsystem", link, sizeof link - 1) > 0 && strstr(link, "class/input"));
    assert(!stat("/tmp/sys/class/input/input0/subsystem/event0", &s) && S_ISDIR(s.st_mode));

    // udevadm trigger asks for the events of devices that are there already.
    assert(put("/tmp/sys/class/input/event0/uevent", "nonsense") < 0 && errno == EINVAL);
    assert(put("/tmp/sys/class/input/event0/uevent", "change\n") == 7);
    device(kernel, "change", "/input0/event0");
    assert(receive(kernel, MSG_DONTWAIT) < 0 && errno == EAGAIN);

    // udevd passes its findings on, to everybody or to one port.
    int udev = uevents(2);
    struct address a = {16, 0, 0, 2};
    socklen_t n = sizeof a;
    assert(sendto(kernel, "found", 5, 0, (void *)&a, sizeof a) == 5 && receive(udev, 0) == 5);
    assert(!strcmp(message, "found") && from.pid && from.groups == 2 && sender.pid == getpid());
    assert(receive(kernel, MSG_DONTWAIT) < 0 && errno == EAGAIN);
    assert(!getsockname(udev, (void *)&a, &n));
    a.groups = 0;
    assert(sendto(kernel, "one", 3, 0, (void *)&a, sizeof a) == 3 && receive(udev, 0) == 3 && !from.groups);
    a.pid = 12345678;
    assert(sendto(kernel, "none", 4, 0, (void *)&a, sizeof a) < 0 && errno == ECONNREFUSED);
    close(udev);
}

// Events carry the wall clock unless a reader asks for another one, and a seat
// manager can take a descriptor away without closing it.
static void clocks(int wall, int steady, int revoked)
{
    struct event a = next(wall), b = next(steady), e;
    struct timespec now;
    assert(a.code == b.code && a.value == b.value);
    assert(!clock_gettime(CLOCK_MONOTONIC, &now) && now.tv_sec - b.sec >= 0 && now.tv_sec - b.sec < 20);
    assert(!clock_gettime(CLOCK_REALTIME, &now) && now.tv_sec - a.sec >= -1 && now.tv_sec - a.sec < 20);
    struct pollfd p = {revoked, POLLIN, 0};
    assert(read(revoked, &e, sizeof e) < 0 && errno == ENODEV);
    assert(poll(&p, 1, 0) == 1 && p.revents & POLLHUP);
    assert(ioctl(revoked, 0x80084502, &e) < 0 && errno == ENODEV);
}

int main(void)
{
    assert(!mkdir("/tmp/sys", 0755) && !mount("sysfs", "/tmp/sys", "sysfs", 0, NULL));
    int kernel = uevents(1);
    sysfs(kernel);
    int keyboard = find("Keyboard"), tablet = find("Tablet"), mouse = find("Mouse");
    assert(keyboard >= 0 && tablet >= 0 && mouse >= 0);
    uint16_t id[4];
    uint64_t bits[12] = {0};
    int abs[6];
    assert(!ioctl(keyboard, 0x80084502, id) && id[0] == 3 && id[1] == 0x627);
    assert(ioctl(keyboard, 0x80604521, bits) == 96 && (bits[0] & (1UL << 30)));
    assert(ioctl(tablet, 0x80084523, bits) == 8 && (bits[0] & 3) == 3);
    assert(!ioctl(tablet, 0x80184540, abs) && !abs[1] && abs[2] == 32767);
    assert(ioctl(mouse, 0x80084522, bits) == 8 && (bits[0] & 0x103) == 0x103);

    mark("shift ready");
    expect(keyboard, 1, 42, 1);
    expect(keyboard, 1, 48, 1);
    expect(keyboard, 1, 48, 0);
    expect(keyboard, 1, 42, 0);
    mark("hold ready");
    expect(keyboard, 1, 30, 1);
    struct event e;
    for (int repeats = 0; repeats < 3;) {
        assert(read(keyboard, &e, sizeof e) == sizeof e);
        repeats += e.type == 1 && e.code == 30 && e.value == 2;
    }
    mark("release ready");
    expect(keyboard, 1, 30, 0);

    mark("tablet ready");
    expect(tablet, 1, 272, 1); // reports list the buttons first
    expect(tablet, 3, 0, 12345);
    expect(tablet, 3, 1, 23456);
    expect(tablet, 1, 272, 0);

    mark("unplug ready");
    long n;
    while ((n = read(keyboard, &e, sizeof e)) == sizeof e)
        assert(!e.type); // the report end that expect left behind
    assert(n < 0 && errno == ENODEV);
    struct pollfd p = {keyboard, POLLIN, 0};
    assert(poll(&p, 1, 0) == 1 && (p.revents & (POLLERR | POLLHUP)));
    assert(find("Keyboard") < 0);
    device(kernel, "remove", "/event0");
    device(kernel, "remove", "/input0");
    assert(access("/tmp/sys/class/input/input0", F_OK) && access("/tmp/sys/dev/char/13:64", F_OK));
    mark("plug ready");
    int again;
    while ((again = find("Keyboard")) < 0)
        usleep(10000);
    assert(read(keyboard, &e, sizeof e) < 0 && errno == ENODEV);
    device(kernel, "add", "/input0");
    device(kernel, "add", "/event0");
    content("/tmp/sys/class/input/input0/name", "Keyboard");
    int steady = find("Keyboard"), revoked = find("Keyboard"), wall = find("Keyboard");
    assert(ioctl(steady, 0x400445a0, &(int){99}) < 0 && errno == EINVAL);
    assert(!ioctl(steady, 0x400445a0, &(int){CLOCK_MONOTONIC}) && !ioctl(revoked, 0x40044591, 0));
    mark("again ready");
    clocks(wall, steady, revoked);
    close(wall);
    close(steady);
    close(revoked);
    expect(again, 1, 46, 1);
    expect(again, 1, 46, 0);

    mark("mouse ready");
    int moved = 0, wheel = 0;
    while (!wheel) {
        e = next(mouse);
        assert(e.type == 2 && (e.code == 0 || e.code == 1 || e.code == 8));
        moved += e.code < 2 ? e.value : 0;
        wheel += e.code == 8 ? e.value : 0;
    }
    assert(moved == 5 - 7 && wheel == 1);
    close(tablet);
    mark("tablet back");
    while ((tablet = find("Tablet")) < 0) // the runner compares free memory
        usleep(10000);
    close(kernel);
    assert(!umount("/tmp/sys") && !rmdir("/tmp/sys"));
    mark("usbinput ok");
}
