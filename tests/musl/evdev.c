// QMP drives a keyboard and tablet. Checks Linux event framing,
// independent readers, wakeup races, ioctl state and bounded overflow.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

struct event {
    long sec, usec;
    uint16_t type, code;
    int value;
};
static int keyboard, tablet;
static const char *path;
static atomic_int tid;
static void *page;
static void mark(const char *s)
{
    puts(s);
    fflush(stdout);
}

static void discover(void)
{
    char buf[1024] = {0};
    int fd = open("/proc/bus/input/devices", O_RDONLY);
    assert(fd >= 3 && read(fd, buf, sizeof buf - 1) > 0 && !close(fd));
    mark(buf);
    assert(strstr(buf, "event0") && strstr(buf, "event1"));
    const char *paths[] = {"/dev/input/event0", "/dev/input/event1"};
    for (int i = 0; i < 2; i++) {
        fd = open(paths[i], O_RDONLY);
        unsigned version;
        uint16_t id[4];
        uint64_t types, bits[12], prop = 0;
        assert(fd >= 3 && !ioctl(fd, 0x80044501, &version) && version == 0x10001);
        assert(!ioctl(fd, 0x80084502, id) && id[0]);
        assert(ioctl(fd, 0x81004506, buf) > 1 && *buf);
        assert(ioctl(fd, 0x80084520, &types) == 8 && (types & 3) == 3);
        assert(ioctl(fd, 0x80604521, bits) == 96);
        assert(ioctl(fd, 0x80044509, &prop) == 4);
        assert(!ioctl(fd, 0x40044590, 1) && !ioctl(fd, 0x40044590, 0));
        assert(ioctl(fd, 0x800445ff, &version) == -1 && errno == ENOTTY);
        if (bits[0] & (1UL << 30)) {
            keyboard = fd;
            path = paths[i];
        } else {
            tablet = fd;
            assert((types & 8) && (bits[272 / 64] & (1UL << (272 % 64))));
            assert(ioctl(fd, 0x80084523, bits) == 8 && (bits[0] & 3) == 3);
            assert(ioctl(fd, 0x80084522, bits) == 8);
        }
    }
    assert(keyboard && tablet);
    assert(!mkdir("/tmp/dev", 0755) && !mount(NULL, "/tmp/dev", "devfs", 0, NULL));
    fd = open("/tmp/dev/input/event0", O_RDONLY);
    assert(fd >= 0 && umount("/tmp/dev") < 0 && errno == EBUSY);
    assert(!close(fd) && !umount("/tmp/dev") && !rmdir("/tmp/dev"));
    long pages = syscall(10000), heap = syscall(10005), slots = syscall(10003);
    for (int i = 0; i < 1000; i++) {
        fd = open(path, O_RDONLY);
        assert(fd == 5 && !close(fd));
    }
    assert(pages == syscall(10000) && heap == syscall(10005) && slots == syscall(10003));
}

static void *block(void *arg)
{
    (void)arg;
    tid = syscall(SYS_gettid);
    int n = read(keyboard, page, 24);
    return (void *)(long)(n < 0 ? errno : 0);
}
static void handler(int sig) { (void)sig; }
static void races(void)
{
    struct sigaction sa = {.sa_handler = handler};
    assert(!sigaction(SIGUSR1, &sa, NULL));
    page = mmap(NULL, 4096, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(page != MAP_FAILED);
    for (int i = 0; i < 3; i++) {
        pthread_t thread;
        tid = 0;
        assert(!pthread_create(&thread, NULL, block, NULL));
        while (!tid || syscall(10001, tid) != 1)
            sched_yield();
        if (i == 0)
            assert(!pthread_kill(thread, SIGUSR1));
        if (i == 1) {
            assert(!close(keyboard) && open(path, O_RDONLY) == keyboard);
        }
        if (i == 2) {
            assert(mmap(page, 4096, 3, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == page);
            mark("remap ready");
        }
        void *r;
        assert(!pthread_join(thread, &r) && (long)r == (i == 0 ? EINTR : i == 1 ? EBADF : EFAULT));
    }
    assert(!munmap(page, 4096));
}
static struct event expect(int fd, int type, int code, int value)
{
    struct event e;
    assert(read(fd, &e, sizeof e) == 24);
    if (e.type != type || e.code != code || (value >= 0 && e.value != value))
        printf("unexpected %u %u %d\n", e.type, e.code, e.value);
    assert(e.type == type && e.code == code && (value < 0 || e.value == value));
    assert(e.usec >= 0 && e.usec < 1000000);
    return e;
}
static void key(int fd, int code, int value)
{
    expect(fd, 1, code, value);
    expect(fd, 0, 0, 0);
}
int main(void)
{
    discover();
    races();
    key(keyboard, 30, 1);
    uint64_t keys[12];
    assert(ioctl(keyboard, 0x80604518, keys) == 96 && (keys[0] & (1UL << 30)));
    int slow = open(path, O_RDONLY | O_NONBLOCK);
    struct event e[3];
    assert(read(slow, e, 23) < 0 && errno == EINVAL);
    assert(read(slow, e, sizeof e) < 0 && errno == EAGAIN);
    int ep = epoll_create1(0);
    struct epoll_event watch = {.events = EPOLLIN, .data.fd = slow};
    assert(!epoll_ctl(ep, EPOLL_CTL_ADD, slow, &watch));
    struct pollfd p = {keyboard, POLLIN, 0};
    assert(!poll(&p, 1, 0) && !epoll_wait(ep, &watch, 1, 0));
    mark("release ready");
    assert(ppoll(&p, 1, NULL, NULL) == 1 && p.revents == POLLIN);
    assert(epoll_wait(ep, &watch, 1, 0) == 1 && watch.data.fd == slow);
    key(keyboard, 30, 0);
    assert(read(slow, e, 49) == 48 && e[0].code == 30 && !e[0].value && !e[1].type);
    assert(ioctl(keyboard, 0x80604518, keys) == 96 && !(keys[0] & (1UL << 30)));
    mark("shift ready");
    assert(epoll_wait(ep, &watch, 1, -1) == 1);
    for (int i = 0; i < 2; i++) {
        int fd = i ? slow : keyboard;
        key(fd, 42, 1);
        key(fd, 48, 1);
        key(fd, 48, 0);
        key(fd, 42, 0);
    }
    mark("tablet ready");
    for (int i = 0; i < 2; i++) {
        int v = expect(tablet, 3, i, -1).value, abs[6];
        assert(!ioctl(tablet, 0x80184540 + i, abs) && abs[0] == v && abs[1] == 0 &&
               abs[2] == 32767);
        assert(v == (i ? 23456 : 12345));
    }
    expect(tablet, 1, 272, 1);
    expect(tablet, 0, 0, 0);
    key(tablet, 272, 0);
    mark("burst ready");
    for (int i = 0; i < 500; i++)
        key(keyboard, 46, !(i % 2));
    expect(slow, 0, 3, 0);
    for (int i = 0; i < 256; i++)
        key(slow, 46, !(i % 2));
    assert(!poll(&p, 1, 0) && !epoll_wait(ep, &watch, 1, 0));
    mark("evdev ok");
}
