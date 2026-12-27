// io_uring on tmpfs, pipes and local sockets: setup errors, every basic
// operation, links, drain, timeouts, cancel, overflow and hostile rings.
#include "uring.h"
#include <poll.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>

static char a[70000], b[70000];
#define P(x) ((uint64_t)(uintptr_t)(x))
static volatile int alarms;
static void on_alarm(int s) { (void)s; alarms++; }
static long now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int setup(void)
{
    struct ring r;
    CHECK(ring_open(&r, 0, 0, 0) == -EINVAL && ring_open(&r, 40000, 0, 0) == -EINVAL);
    CHECK(ring_open(&r, 8, 4, 0) == -EINVAL && ring_open(&r, 8, 2 | 1 << 8, 0) == -EINVAL); // SQ_AFF, COOP_TASKRUN
    CHECK(ring_open(&r, 8, 1 << 13, 0) == -EINVAL && ring_open(&r, 8, 8, 4) == -EINVAL);
    CHECK(syscall(425, 8, NULL) < 0 && errno == EFAULT);
    CHECK(!ring_open(&r, 5, 8, 100) && r.p.sq == 8 && r.p.cq == 128);
    char path[64], link[64] = {0};
    snprintf(path, sizeof path, "/proc/self/fd/%d", r.fd);
    CHECK(readlink(path, link, sizeof link) > 0 && !strcmp(link, "anon_inode:[io_uring]"));
    CHECK(fcntl(r.fd, F_GETFD) == FD_CLOEXEC && read(r.fd, b, 8) < 0 && errno == EINVAL);
    CHECK(mmap(0, 1 << 20, PROT_READ, MAP_SHARED, r.fd, 0) == MAP_FAILED && errno == EINVAL);
    CHECK(mmap(0, 4096, PROT_READ, MAP_SHARED, r.fd, 0x20000000) == MAP_FAILED);
    CHECK(syscall(426, 0, 0, 0, 0, 0, 0) < 0 && errno == EOPNOTSUPP);
    CHECK(syscall(426, 999, 0, 0, 0, 0, 0) < 0 && errno == EBADF);
    CHECK(syscall(426, r.fd, 0, 0, 1 << 10, 0, 0) < 0 && errno == EINVAL);
    struct { uint8_t last, count, x[14]; struct { uint8_t op, y; uint16_t flags; unsigned z; } ops[64]; } probe = {0};
    CHECK(!syscall(427, r.fd, 8, &probe, 64) && probe.ops[22].flags == 1 && !probe.ops[30].flags && !probe.ops[40].flags);
    ring_close(&r);
    CHECK(!ring_open(&r, 8, 1 << 6 | 1 << 12, 0) && enter(&r, 0, 0) == -EBADFD);
    CHECK(!syscall(427, r.fd, 12, NULL, 0) && one(&r, (struct sqe){0}) == 0);
    ring_close(&r);
    CHECK(!ring_open(&r, 8, 1 << 16, 0) && !r.p.so.w6 && one(&r, (struct sqe){0}) == 0);
    ring_close(&r);
    return 0;
}

static int files(struct ring *r)
{
    CHECK(one(r, (struct sqe){.op = 18, .fd = AT_FDCWD, .addr = P("/tmp/none"), .opflags = O_RDONLY}) == -ENOENT);
    int fd = one(r, (struct sqe){.op = 18, .fd = AT_FDCWD, .addr = P("/tmp/ring"), .len = 0600, .opflags = O_CREAT | O_RDWR});
    CHECK(fd >= 0);
    struct iovec v[2] = {{a, 1000}, {a + 1000, 69000}};
    CHECK(one(r, (struct sqe){.op = 2, .fd = fd, .addr = P(v), .len = 2}) == 70000);
    CHECK(one(r, (struct sqe){.op = 22, .fd = fd, .addr = P(b), .len = 70000}) == 70000 && !memcmp(a, b, 70000));
    CHECK(one(r, (struct sqe){.op = 22, .fd = fd, .off = 69990, .addr = P(b), .len = 100}) == 10);
    CHECK(one(r, (struct sqe){.op = 22, .fd = fd, .off = 1, .addr = 16, .len = 100}) == -EFAULT);
    CHECK(one(r, (struct sqe){.op = 23, .fd = fd, .off = 10, .addr = P("xyz"), .len = 3}) == 3);
    CHECK(lseek(fd, 5, SEEK_SET) == 5);
    v[0] = (struct iovec){b, 8};
    CHECK(one(r, (struct sqe){.op = 1, .fd = fd, .off = -1, .addr = P(v), .len = 1}) == 8);
    CHECK(!memcmp(b, a + 5, 5) && !memcmp(b + 5, "xyz", 3) && lseek(fd, 0, SEEK_CUR) == 13);
    CHECK(one(r, (struct sqe){.op = 3, .fd = fd}) == 0 && one(r, (struct sqe){.op = 3, .fd = fd, .opflags = 2}) == -EINVAL);
    struct statx x;
    CHECK(one(r, (struct sqe){.op = 21, .fd = AT_FDCWD, .addr = P("/tmp/ring"), .len = 0x7ff, .off = P(&x)}) == 0 && x.stx_size == 70000);
    // Registered buffers and files.
    struct iovec reg[2] = {{a, 4096}, {b, 8192}};
    CHECK(!syscall(427, r->fd, 0, reg, 2) && syscall(427, r->fd, 0, reg, 2) < 0 && errno == EBUSY);
    CHECK(one(r, (struct sqe){.op = 4, .fd = fd, .addr = P(b + 100), .len = 5000, .buf = 1}) == 5000 && !memcmp(b + 100, a, 10));
    CHECK(one(r, (struct sqe){.op = 4, .fd = fd, .addr = P(b + 100), .len = 8193, .buf = 1}) == -EFAULT);
    CHECK(one(r, (struct sqe){.op = 5, .fd = fd, .addr = P(a), .len = 1, .buf = 2}) == -EFAULT);
    CHECK(!syscall(427, r->fd, 1, NULL, 0) && syscall(427, r->fd, 1, NULL, 0) < 0 && errno == ENXIO);
    int set[3] = {fd, -1, r->fd};
    CHECK(syscall(427, r->fd, 2, set, 3) < 0 && errno == EBADF);
    CHECK(!syscall(427, r->fd, 2, set, 2));
    CHECK(one(r, (struct sqe){.op = 19, .fd = fd}) == 0 && fcntl(fd, F_GETFD) < 0);
    CHECK(one(r, (struct sqe){.op = 19, .fd = fd}) == -EBADF && one(r, (struct sqe){.op = 19, .fd = r->fd}) == -EBADF);
    CHECK(one(r, (struct sqe){.op = 22, .flags = FIXED, .fd = 0, .addr = P(b), .len = 9}) == 9);
    CHECK(one(r, (struct sqe){.op = 22, .flags = FIXED, .fd = 1, .addr = P(b), .len = 9}) == -EBADF);
    CHECK(one(r, (struct sqe){.op = 22, .flags = FIXED, .fd = 0x40000000, .addr = P(b), .len = 9}) == -EBADF);
    int zero = open("/dev/zero", O_RDWR);
    struct { unsigned off, resv; uint64_t fds; } up = {1, 0, P(&zero)};
    CHECK(syscall(427, r->fd, 6, &up, 1) == 1 && one(r, (struct sqe){.op = 22, .flags = FIXED, .fd = 1, .addr = P(b), .len = 9}) == 9 && !b[0]);
    CHECK(!syscall(427, r->fd, 3, NULL, 0) && !close(zero));
    CHECK(one(r, (struct sqe){.op = 36, .fd = AT_FDCWD, .addr = P("/tmp/ring")}) == 0 && access("/tmp/ring", F_OK));
    CHECK(one(r, (struct sqe){.op = 200}) == -EINVAL && one(r, (struct sqe){.op = 0, .flags = 128}) == -EINVAL);
    return 0;
}

// Descriptors that exist only in the table of the ring.
static int direct(struct ring *r)
{
    struct { unsigned n, flags; uint64_t resv, data, tags; } reg = {.n = 4, .flags = 1};
    struct { unsigned off, resv; uint64_t data, tags; unsigned n, resv2; } up = {.off = 3, .n = 1};
    struct sqe make = {.op = 18, .fd = AT_FDCWD, .addr = P("/tmp/direct"), .len = 0600, .opflags = O_CREAT | O_RDWR, .file = 2};
    CHECK(one(r, make) == -ENXIO && !syscall(427, r->fd, 13, &reg, sizeof reg));
    int lowest = dup(0);
    CHECK(!close(lowest) && one(r, make) == 0);
    make.file = ~0u;
    CHECK(one(r, make) == 0 && one(r, make) == 2 && one(r, make) == 3 && one(r, make) == -ENFILE);
    make.file = 9;
    CHECK(one(r, make) == -EINVAL);
    make.file = 1, make.opflags |= O_CLOEXEC;
    CHECK(one(r, make) == -EINVAL);
    CHECK(one(r, (struct sqe){.op = 23, .flags = FIXED, .fd = 1, .addr = P("direct"), .len = 6}) == 6);
    CHECK(one(r, (struct sqe){.op = 22, .flags = FIXED, .fd = 2, .addr = P(b), .len = 9}) == 6 && !memcmp(b, "direct", 6));
    CHECK(one(r, (struct sqe){.op = 19, .file = 3}) == 0 && one(r, (struct sqe){.op = 19, .file = 3}) == -EBADF);
    CHECK(one(r, (struct sqe){.op = 45, .fd = AF_UNIX, .off = SOCK_STREAM, .file = ~0u}) == 2);
    int none = -1, fds[2] = {0, 1};
    up.data = P(&none);
    CHECK(syscall(427, r->fd, 14, &up, sizeof up) == 1);
    CHECK(one(r, (struct sqe){.op = 20, .addr = P(fds), .len = 2, .off = -1}) == 1 && fds[0] == 3 && fds[1] == 1);
    CHECK(dup(0) == lowest && !close(lowest));
    // A malformed request inside a chain does not cut the chain in two.
    push(r, (struct sqe){.op = 0, .flags = 4, .data = 1});
    push(r, (struct sqe){.op = 99, .flags = 4, .data = 2});
    push(r, (struct sqe){.op = 0, .data = 3});
    CHECK(enter(r, 3, 3) == 3 && pop(r).res == -ECANCELED && pop(r).res == -EINVAL && pop(r).res == -ECANCELED);
    CHECK(!syscall(427, r->fd, 3, NULL, 0) && !unlink("/tmp/direct"));
    // Holes in the buffer table.
    struct iovec v = {b, 100};
    CHECK(!syscall(427, r->fd, 15, &reg, sizeof reg));
    struct sqe rd = {.op = 4, .fd = open("/dev/zero", O_RDONLY), .addr = P(b), .len = 100, .buf = 3};
    up.data = P(&v);
    CHECK(one(r, rd) == -EFAULT && syscall(427, r->fd, 16, &up, sizeof up) == 1 && one(r, rd) == 100);
    CHECK(!syscall(427, r->fd, 1, NULL, 0) && !close(rd.fd));
    return 0;
}

static int waiting(struct ring *r)
{
    int p[2], q[2];
    CHECK(!pipe(p) && !pipe(q));
    push(r, (struct sqe){.op = 22, .fd = p[0], .addr = P(b), .len = 100, .data = 1});
    CHECK(enter(r, 1, 0) == 1 && !ready(r));
    CHECK(write(p[1], "hello", 5) == 5);
    struct pollfd f = {r->fd, POLLIN, 0}; // completes without another enter
    CHECK(poll(&f, 1, 2000) == 1 && f.revents == POLLIN);
    struct cqe c = pop(r);
    CHECK(c.data == 1 && c.res == 5 && !memcmp(b, "hello", 5));
    // Arguments may change once submitted.
    struct iovec v = {b, 3};
    push(r, (struct sqe){.op = 1, .fd = p[0], .addr = P(&v), .len = 1, .data = 2});
    push(r, (struct sqe){.op = 6, .fd = q[0], .opflags = POLLIN, .data = 3});
    CHECK(enter(r, 2, 0) == 2);
    v = (struct iovec){NULL, 0};
    CHECK(write(p[1], "abc", 3) == 3 && enter(r, 0, 1) == 0);
    c = pop(r);
    CHECK(c.data == 2 && c.res == 3 && !memcmp(b, "abc", 3));
    CHECK(write(q[1], "x", 1) == 1 && enter(r, 0, 1) == 0);
    c = pop(r);
    CHECK(c.data == 3 && c.res == POLLIN && read(q[0], b, 1) == 1);
    CHECK(one(r, (struct sqe){.op = 22, .fd = q[0], .addr = P(b), .len = 1, .opflags = 8}) == -EAGAIN);
    // Another thread of control satisfies a sleeping enter.
    push(r, (struct sqe){.op = 22, .fd = p[0], .addr = P(b), .len = 9, .data = 4});
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        usleep(30000);
        _exit(write(p[1], "child", 5) != 5);
    }
    CHECK(enter(r, 1, 1) == 1 && pop(r).res == 5);
    int status;
    CHECK(wait(&status) == pid && !status);
    // A timeout that fires ends a wait for more completions than there are.
    long soon[2] = {0, 50000000};
    push(r, (struct sqe){.op = 11, .fd = -1, .addr = P(soon), .len = 1, .data = 5});
    alarm(5);
    CHECK(enter(r, 1, 4) == 1 && ready(r) == 1 && !alarms);
    alarm(0);
    CHECK(pop(r).res == -ETIME);
    // Epoll watches the ring, an eventfd counts completions.
    int ep = epoll_create1(0), ev = eventfd(0, EFD_NONBLOCK);
    struct epoll_event e = {.events = EPOLLIN};
    CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, r->fd, &e) && !epoll_wait(ep, &e, 1, 0));
    CHECK(!syscall(427, r->fd, 4, &ev, 1));
    push(r, (struct sqe){0});
    push(r, (struct sqe){0});
    CHECK(enter(r, 2, 0) == 2 && epoll_wait(ep, &e, 1, 0) == 1);
    eventfd_t count;
    CHECK(!eventfd_read(ev, &count) && count == 2 && !syscall(427, r->fd, 5, NULL, 0));
    pop(r), pop(r);
    // EINTR, a time limit and a mask on the wait.
    sigaction(SIGALRM, &(struct sigaction){.sa_handler = on_alarm, .sa_flags = SA_RESTART}, NULL);
    alarm(1);
    CHECK(enter(r, 0, 1) == -EINTR && alarms == 1);
    struct timespec ts = {0, 50000000};
    struct { uint64_t mask; unsigned size, pad; uint64_t ts; } arg = {0, 8, 0, P(&ts)};
    long start = now();
    CHECK(syscall(426, r->fd, 0, 1, 1 | 8, &arg, sizeof arg) < 0 && errno == ETIME && now() - start >= 49);
    close(ep); close(ev); close(p[0]); close(p[1]); close(q[0]); close(q[1]);
    return 0;
}

static int chains(struct ring *r)
{
    int p[2], fd = open("/tmp/link", O_CREAT | O_RDWR | O_TRUNC, 0600);
    CHECK(!pipe(p) && fd >= 0);
    struct cqe c[8];
    // write, sync and read back in order
    push(r, (struct sqe){.op = 23, .flags = LINK, .fd = fd, .addr = P("chain"), .len = 5, .data = 1});
    push(r, (struct sqe){.op = 3, .flags = LINK | SKIP, .fd = fd, .data = 2});
    push(r, (struct sqe){.op = 22, .fd = fd, .addr = P(b), .len = 5, .data = 3});
    CHECK(enter(r, 3, 2) == 3 && ready(r) == 2);
    c[0] = pop(r), c[1] = pop(r);
    CHECK(c[0].data == 1 && c[0].res == 5 && c[1].data == 3 && c[1].res == 5 && !memcmp(b, "chain", 5));
    // A short read breaks a link but not a hard one.
    for (int hard = 0; hard < 2; hard++) {
        push(r, (struct sqe){.op = 22, .flags = hard ? HARD : LINK, .fd = fd, .addr = P(b), .len = 50, .data = 1});
        push(r, (struct sqe){.data = 2});
        CHECK(enter(r, 2, 2) == 2 && pop(r).res == 5 && pop(r).res == (hard ? 0 : -ECANCELED));
    }
    // A malformed member cancels its chain and ends the batch.
    push(r, (struct sqe){.flags = LINK, .data = 1});
    push(r, (struct sqe){.op = 99, .data = 2});
    push(r, (struct sqe){.data = 3});
    CHECK(enter(r, 3, 0) == 2 && ready(r) == 2 && pop(r).res == -ECANCELED && pop(r).res == -EINVAL);
    CHECK(enter(r, 1, 1) == 1 && pop(r).data == 3);
    // Pipe data arrives later, then a file read runs without the submitter.
    push(r, (struct sqe){.op = 22, .flags = LINK, .fd = p[0], .addr = P(b), .len = 2, .data = 1});
    push(r, (struct sqe){.op = 22, .fd = fd, .addr = P(b + 2), .len = 5, .data = 2});
    push(r, (struct sqe){.flags = DRAIN, .data = 3});
    push(r, (struct sqe){.data = 4});
    CHECK(enter(r, 4, 0) == 4 && !ready(r) && write(p[1], "ok", 2) == 2);
    CHECK(enter(r, 0, 4) == 0);
    for (int i = 0; i < 4; i++) {
        c[i] = pop(r);
        CHECK(c[i].data == (unsigned)i + 1);
    }
    CHECK(!memcmp(b, "okchain", 7));
    // Timeouts: alone, by count, removed, updated and linked.
    struct timespec ts = {0, 40000000}, far = {100, 0}, bad = {0, -1};
    long start = now();
    CHECK(one(r, (struct sqe){.op = 11, .addr = P(&ts), .len = 1}) == -ETIME && now() - start >= 39);
    CHECK(one(r, (struct sqe){.op = 11, .addr = P(&bad), .len = 1}) == -EINVAL);
    push(r, (struct sqe){.op = 11, .addr = P(&far), .len = 1, .off = 2, .data = 1});
    push(r, (struct sqe){.data = 2});
    push(r, (struct sqe){.data = 3});
    CHECK(enter(r, 3, 3) == 3 && pop(r).data == 2 && pop(r).data == 3);
    c[0] = pop(r);
    CHECK(c[0].data == 1 && !c[0].res);
    push(r, (struct sqe){.op = 11, .addr = P(&far), .len = 1, .data = 5});
    push(r, (struct sqe){.op = 12, .addr = 6, .data = 7});
    push(r, (struct sqe){.op = 12, .addr = 5, .data = 8});
    CHECK(enter(r, 3, 3) == 3 && pop(r).res == -ENOENT);
    c[0] = pop(r), c[1] = pop(r);
    CHECK(c[0].data == 5 && c[0].res == -ECANCELED && c[1].data == 8 && !c[1].res);
    push(r, (struct sqe){.op = 11, .addr = P(&far), .len = 1, .data = 5});
    push(r, (struct sqe){.op = 12, .addr = 5, .opflags = 2, .off = P(&ts), .data = 8});
    CHECK(enter(r, 2, 2) == 2 && pop(r).data == 8 && pop(r).res == -ETIME);
    push(r, (struct sqe){.op = 22, .flags = LINK, .fd = p[0], .addr = P(b), .len = 2, .data = 1});
    push(r, (struct sqe){.op = 15, .addr = P(&ts), .len = 1, .data = 2});
    CHECK(enter(r, 2, 2) == 2);
    c[0] = pop(r), c[1] = pop(r);
    CHECK(c[0].data == 2 && c[0].res == -ETIME && c[1].data == 1 && c[1].res == -ECANCELED);
    push(r, (struct sqe){.flags = LINK, .data = 1});
    push(r, (struct sqe){.op = 15, .addr = P(&ts), .len = 1, .data = 2});
    CHECK(enter(r, 2, 2) == 2 && !pop(r).res && pop(r).res == -ECANCELED);
    CHECK(one(r, (struct sqe){.op = 15, .addr = P(&ts), .len = 1}) == -EINVAL);
    // Cancel by data, by descriptor and everything.
    for (int i = 0; i < 4; i++)
        push(r, (struct sqe){.op = 6, .fd = p[0], .opflags = POLLIN, .data = 10 + i});
    CHECK(enter(r, 4, 0) == 4 && !ready(r));
    push(r, (struct sqe){.op = 14, .addr = 10, .data = 20});
    CHECK(enter(r, 1, 2) == 1 && pop(r).res == -ECANCELED && !pop(r).res);
    push(r, (struct sqe){.op = 7, .addr = 11, .data = 20});
    CHECK(enter(r, 1, 2) == 1 && pop(r).data == 11 && !pop(r).res);
    push(r, (struct sqe){.op = 14, .fd = p[0], .opflags = 1 | 2, .data = 20});
    CHECK(enter(r, 1, 3) == 1 && pop(r).data == 12 && pop(r).data == 13 && pop(r).res == 2);
    CHECK(one(r, (struct sqe){.op = 14, .addr = 10}) == -ENOENT);
    close(p[0]); close(p[1]); close(fd);
    CHECK(!unlink("/tmp/link"));
    return 0;
}

static int sockets(struct ring *r)
{
    struct sockaddr_un name = {AF_UNIX, "/tmp/usock"};
    int l = one(r, (struct sqe){.op = 45, .fd = AF_UNIX, .off = SOCK_STREAM}), k = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(l >= 0 && !bind(l, (void *)&name, sizeof name) && !listen(l, 4));
    push(r, (struct sqe){.op = 13, .fd = l, .opflags = SOCK_CLOEXEC, .data = 1});
    CHECK(enter(r, 1, 0) == 1 && !ready(r));
    push(r, (struct sqe){.op = 16, .fd = k, .addr = P(&name), .off = sizeof name, .data = 2});
    CHECK(enter(r, 1, 2) == 1);
    struct cqe x = pop(r), y = pop(r);
    int s = x.data == 1 ? x.res : y.res;
    CHECK(s >= 0 && !(x.data == 1 ? y.res : x.res) && fcntl(s, F_GETFD) == FD_CLOEXEC);
    push(r, (struct sqe){.op = 27, .fd = s, .addr = P(b), .len = 10, .opflags = MSG_WAITALL, .data = 3});
    CHECK(enter(r, 1, 0) == 1 && send(k, "12345", 5, 0) == 5);
    usleep(20000);
    CHECK(!ready(r));
    push(r, (struct sqe){.op = 26, .fd = k, .addr = P("67890"), .len = 5, .data = 9});
    CHECK(enter(r, 1, 2) == 1);
    x = pop(r), y = pop(r);
    CHECK(x.res + y.res == 15 && !memcmp(b, "1234567890", 10));
    // Message headers are copied at submission, descriptors still pass.
    union { char c[CMSG_SPACE(4)]; long align; } ctl = {0};
    struct iovec v = {b, 4}, w = {"msg!", 4};
    struct msghdr in = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = ctl.c, .msg_controllen = sizeof ctl};
    push(r, (struct sqe){.op = 10, .fd = s, .addr = P(&in), .len = 1, .data = 4});
    CHECK(enter(r, 1, 0) == 1);
    v = (struct iovec){0};
    union { char c[CMSG_SPACE(4)]; long align; } mine = {0};
    struct msghdr out = {.msg_iov = &w, .msg_iovlen = 1, .msg_control = mine.c, .msg_controllen = sizeof mine};
    struct cmsghdr *h = CMSG_FIRSTHDR(&out);
    *h = (struct cmsghdr){.cmsg_len = CMSG_LEN(4), .cmsg_level = SOL_SOCKET, .cmsg_type = SCM_RIGHTS};
    memcpy(CMSG_DATA(h), &r->fd, 4);
    CHECK(one(r, (struct sqe){.op = 9, .fd = k, .addr = P(&out), .len = 1}) == -EINVAL); // ring over a socket
    memcpy(CMSG_DATA(h), &l, 4);
    push(r, (struct sqe){.op = 9, .fd = k, .addr = P(&out), .len = 1, .data = 5});
    CHECK(enter(r, 1, 2) == 1 && pop(r).res == 4 && pop(r).res == 4);
    int got;
    memcpy(&got, CMSG_DATA(CMSG_FIRSTHDR(&in)), 4);
    CHECK(!memcmp(b, "msg!", 4) && fcntl(got, F_GETFD) >= 0 && !close(got));
    CHECK(one(r, (struct sqe){.op = 27, .fd = 0, .addr = P(b), .len = 1}) == -ENOTSOCK);
    CHECK(one(r, (struct sqe){.op = 34, .fd = k, .len = SHUT_WR}) == 0);
    CHECK(one(r, (struct sqe){.op = 27, .fd = s, .addr = P(b), .len = 9}) == 0);
    CHECK(!close(k) && one(r, (struct sqe){.op = 26, .fd = s, .addr = P(b), .len = 9}) == -EPIPE);
    close(s); close(l);
    return unlink("/tmp/usock");
}

static int hostile(void)
{
    struct ring r;
    CHECK(!ring_open(&r, 4, 8, 4));
    // Overflow keeps every completion and reports it.
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 4; j++)
            push(&r, (struct sqe){.data = i * 4 + j});
        CHECK(enter(&r, 4, 0) == 4);
    }
    CHECK(ready(&r) == 4 && (*WORD(&r, r.p.so.w4) & 2));
    for (unsigned i = 0; i < 12; i++) {
        if (!ready(&r))
            CHECK(enter(&r, 0, 1) == 0);
        CHECK(pop(&r).data == i);
    }
    CHECK(!(*WORD(&r, r.p.so.w4) & 2));
    unsigned *tail = WORD(&r, r.p.so.tail), *array = WORD(&r, r.p.so.w6);
    array[*tail & 3] = 0xfffffff0;
    ++*tail;
    CHECK(enter(&r, 1, 0) == 0 && *WORD(&r, r.p.so.w5) == 1 && !ready(&r));
    *tail += 1000000; // more than fits: at most one lap is taken
    CHECK(enter(&r, 100, 0) <= 4);
    *WORD(&r, r.p.co.head) = 0x12345678;
    *WORD(&r, r.p.so.mask) = ~0u;
    *WORD(&r, r.p.co.mask) = ~0u;
    *WORD(&r, r.p.so.head) = 77;
    CHECK(enter(&r, 4, 1) <= 4);
    ring_close(&r);
    // Exit and exec with requests in flight, by the owner and by a peer.
    for (int i = 0; i < 3; i++) {
        int p[2], status;
        CHECK(!pipe(p) && !ring_open(&r, 8, 0, 0));
        pid_t pid = fork();
        CHECK(pid >= 0);
        if (!pid) {
            struct timespec ts = {50, 0};
            push(&r, (struct sqe){.op = 22, .flags = LINK, .fd = p[0], .addr = P(b), .len = 5, .data = 1});
            push(&r, (struct sqe){.op = 15, .addr = P(&ts), .len = 1, .data = 2});
            push(&r, (struct sqe){.flags = DRAIN, .data = 3});
            if (enter(&r, 3, 0) != 3)
                _exit(9);
            if (i == 1)
                execl("/proc/self/exe", "uring", "nothing", NULL);
            if (i == 2)
                raise(SIGKILL);
            _exit(0);
        }
        CHECK(wait(&status) == pid && status == (i == 2 ? SIGKILL : 0));
        CHECK(ready(&r) == 3 && write(p[1], "later", 5) == 5);
        ring_close(&r);
        close(p[0]); close(p[1]);
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "nothing"))
        return 0;
    for (unsigned i = 0; i < sizeof a; i++)
        a[i] = i * 7 + i / 251;
    struct ring r;
    long before = 0;
    for (int i = 0; i < 2; i++) { // the second round must not lose pages
        CHECK(!setup() && !ring_open(&r, 32, 0, 0));
        CHECK(!files(&r) && !direct(&r) && !waiting(&r) && !chains(&r) && !sockets(&r) && !hostile());
        ring_close(&r);
        alarms = 0;
        if (!i)
            before = syscall(10000);
    }
    CHECK(syscall(10000) == before);
    puts("uring ok");
    return 0;
}
