// Multishot io_uring requests: accept, recv, recvmsg, read, poll with updates
// and timeouts. Each posts completions with F_MORE until it ends.
#include "uring.h"
#include <poll.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#define P(x) ((uint64_t)(uintptr_t)(x))
enum { BUFFER = 1, MORE = 2, NONEMPTY = 4 };
static char pool[16][256];

static int next(struct ring *r, unsigned data, int res, unsigned flags)
{
    if (!ready(r) && enter(r, 0, 1))
        return 0;
    struct cqe c = pop(r);
    if (c.data == data && c.res == res && c.flags == flags)
        return 1;
    printf("data %u res %d flags %#x, not %u %d %#x\n", (unsigned)c.data, c.res, c.flags, data, res, flags);
    return 0;
}

static int accepts(struct ring *r)
{
    struct sockaddr_un name = {AF_UNIX, "/tmp/multi"};
    int l = socket(AF_UNIX, SOCK_STREAM, 0), c[3];
    CHECK(l >= 0 && !bind(l, (void *)&name, sizeof name) && !listen(l, 8));
    push(r, (struct sqe){.op = 13, .ioprio = 1, .fd = l, .opflags = SOCK_CLOEXEC, .data = 1});
    CHECK(enter(r, 1, 0) == 1 && !ready(r));
    for (int i = 0; i < 3; i++) {
        c[i] = socket(AF_UNIX, SOCK_STREAM, 0);
        CHECK(!connect(c[i], (void *)&name, sizeof name) && !enter(r, 0, 1));
        struct cqe q = pop(r);
        CHECK(q.data == 1 && q.flags == MORE && q.res >= 0 && fcntl(q.res, F_GETFD) == FD_CLOEXEC);
        close(q.res);
        close(c[i]);
    }
    push(r, (struct sqe){.op = 14, .addr = 1, .data = 2});
    CHECK(enter(r, 1, 2) == 1 && next(r, 1, -ECANCELED, 0) && next(r, 2, 0, 0));
    push(r, (struct sqe){.op = 13, .ioprio = 1, .fd = l, .data = 1});
    CHECK(enter(r, 1, 0) == 1 && !shutdown(l, SHUT_RDWR) && !enter(r, 0, 1) && pop(r).flags == 0);
    close(l);
    return unlink("/tmp/multi");
}

static int receives(struct ring *r)
{
    int s[2], p[2];
    CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, s) && !pipe(p));
    CHECK(one(r, (struct sqe){.op = 27, .ioprio = 2, .fd = s[0]}) == -EINVAL);
    CHECK(one(r, (struct sqe){.op = 27, .flags = SELECT, .ioprio = 2, .fd = s[0], .len = 5}) == -EINVAL);
    CHECK(one(r, (struct sqe){.op = 31, .fd = 4, .addr = P(pool), .len = 256}) == 0);
    push(r, (struct sqe){.op = 27, .flags = SELECT, .ioprio = 2, .fd = s[0], .data = 1});
    CHECK(enter(r, 1, 0) == 1 && !ready(r));
    CHECK(send(s[1], "one", 3, 0) == 3 && next(r, 1, 3, BUFFER | MORE) && !memcmp(pool[0], "one", 3));
    CHECK(send(s[1], "three", 5, 0) == 5 && next(r, 1, 5, BUFFER | MORE | 1 << 16) && !memcmp(pool[1], "three", 5));
    // The rest of the buffers, then none.
    for (int i = 0; i < 3; i++)
        CHECK(send(s[1], "x", 1, 0) == 1);
    CHECK(next(r, 1, 1, BUFFER | MORE | 2 << 16) && next(r, 1, 1, BUFFER | MORE | 3 << 16));
    CHECK(next(r, 1, -ENOBUFS, 0) && recv(s[0], pool, 9, 0) == 1);
    // Two messages at once say that there is more.
    CHECK(one(r, (struct sqe){.op = 31, .fd = 4, .addr = P(pool), .len = 256}) == 0);
    CHECK(send(s[1], "a", 1, 0) == 1 && send(s[1], "b", 1, 0) == 1);
    push(r, (struct sqe){.op = 27, .flags = SELECT, .ioprio = 2, .fd = s[0], .data = 1});
    CHECK(enter(r, 1, 2) == 1 && next(r, 1, 1, BUFFER | MORE | NONEMPTY) && next(r, 1, 1, BUFFER | MORE | 1 << 16));
    CHECK(!close(s[1]) && next(r, 1, 0, 0) && !close(s[0]));
    // A pipe, read until its end.
    CHECK(one(r, (struct sqe){.op = 49, .fd = p[0]}) == -EINVAL);
    push(r, (struct sqe){.op = 49, .flags = SELECT, .fd = p[0], .off = -1, .data = 3});
    CHECK(enter(r, 1, 0) == 1 && write(p[1], "pipe", 4) == 4 && next(r, 3, 4, BUFFER | MORE | 2 << 16));
    CHECK(!close(p[1]) && !enter(r, 0, 1) && !pop(r).res && !close(p[0]));
    one(r, (struct sqe){.op = 32, .fd = 9});
    return 0;
}

static int messages(struct ring *r)
{
    struct sockaddr_un a = {AF_UNIX, "/tmp/from"}, b = {AF_UNIX, "/tmp/to"};
    int u = socket(AF_UNIX, SOCK_DGRAM, 0), v = socket(AF_UNIX, SOCK_DGRAM, 0), on = 1;
    CHECK(!bind(u, (void *)&a, sizeof a) && !bind(v, (void *)&b, sizeof b));
    CHECK(!setsockopt(v, SOL_SOCKET, SO_PASSCRED, &on, sizeof on));
    CHECK(one(r, (struct sqe){.op = 31, .fd = 3, .addr = P(pool), .len = 256, .buf = 1}) == 0);
    struct msghdr m = {.msg_namelen = 120, .msg_controllen = 64};
    push(r, (struct sqe){.op = 10, .flags = SELECT, .ioprio = 2, .fd = v, .addr = P(&m), .len = 1, .buf = 1, .data = 5});
    CHECK(enter(r, 1, 0) == 1);
    memset(&m, 0xff, sizeof m);
    struct { unsigned name, control, payload, flags; } h;
    for (int i = 0; i < 2; i++) {
        CHECK(sendto(u, "datagram", i ? 0 : 8, 0, (void *)&b, sizeof b) == (i ? 0 : 8));
        CHECK(next(r, 5, 16 + 120 + 64 + (i ? 0 : 8), BUFFER | MORE | i << 16));
        memcpy(&h, pool[i], sizeof h);
        CHECK(h.payload == (i ? 0 : 8) && h.control == CMSG_SPACE(12) && h.name > 2 && !(h.flags & MSG_TRUNC));
        CHECK(!strcmp(pool[i] + 16 + 2, "/tmp/from") && !memcmp(pool[i] + 200, "datagram", i ? 0 : 8));
    }
    CHECK(sendto(u, pool, 100, 0, (void *)&b, sizeof b) == 100 && next(r, 5, 256, BUFFER | MORE | 2 << 16));
    memcpy(&h, pool[2], sizeof h);
    CHECK(h.payload == 56 && (h.flags & MSG_TRUNC));
    CHECK(next(r, 5, -ENOBUFS, 0)); // without another message
    close(u); close(v);
    return unlink("/tmp/from") | unlink("/tmp/to");
}

static int polls(struct ring *r)
{
    int e = eventfd(0, EFD_NONBLOCK), p[2];
    eventfd_t n;
    CHECK(!pipe(p));
    push(r, (struct sqe){.op = 6, .fd = e, .len = 1, .opflags = POLLIN, .data = 1});
    CHECK(enter(r, 1, 0) == 1 && !ready(r));
    for (int i = 0; i < 3; i++) // the level stays, each write counts
        CHECK(!eventfd_write(e, 1) && next(r, 1, POLLIN, MORE) && !enter(r, 0, 0) && !ready(r));
    CHECK(!eventfd_read(e, &n) && n == 3 && !ready(r));
    // Now also writable, with new user data.
    push(r, (struct sqe){.op = 7, .addr = 1, .off = 8, .len = 1 | 2 | 4, .opflags = POLLOUT, .data = 2});
    CHECK(enter(r, 1, 2) == 1 && next(r, 2, 0, 0) && next(r, 8, POLLOUT, MORE));
    push(r, (struct sqe){.op = 7, .addr = 1, .off = 8, .len = 4, .data = 2});
    push(r, (struct sqe){.op = 7, .addr = 8, .data = 3});
    CHECK(enter(r, 2, 3) == 2 && next(r, 2, -ENOENT, 0) && next(r, 8, -ECANCELED, 0) && next(r, 3, 0, 0));
    push(r, (struct sqe){.op = 6, .fd = p[0], .len = 1, .opflags = POLLIN, .data = 1});
    CHECK(enter(r, 1, 0) == 1 && !close(p[1]) && next(r, 1, POLLHUP, MORE));
    CHECK(one(r, (struct sqe){.op = 14, .addr = 1}) == -7777 && pop(r).res == 0);
    close(p[0]); close(e);
    return 0;
}

// A completion that raises the polled event ends the request.
static int loops(void)
{
    struct ring r;
    int e = eventfd(0, EFD_NONBLOCK), ep = epoll_create1(0);
    struct epoll_event ev = {.events = EPOLLIN};
    for (int how = 0; how < 3; how++) {
        CHECK(!ring_open(&r, 8, 0, 0));
        int fd = how == 0 ? e : how == 1 ? r.fd : ep;
        CHECK(how || !syscall(427, r.fd, 4, &e, 1));
        CHECK(how != 2 || !epoll_ctl(ep, EPOLL_CTL_ADD, r.fd, &ev));
        push(&r, (struct sqe){.op = 6, .fd = fd, .len = 1, .opflags = POLLIN, .data = 1});
        push(&r, (struct sqe){.data = 2});
        CHECK(enter(&r, 2, 2) == 2 && ready(&r) == 2 && next(&r, 2, 0, 0) && next(&r, 1, POLLIN, 0));
        usleep(20000);
        CHECK(!enter(&r, 0, 0) && !ready(&r));
        ring_close(&r);
    }
    close(e); close(ep);
    return 0;
}

static int limits(struct ring *r)
{
    struct timespec ts = {0, 20000000};
    push(r, (struct sqe){.op = 11, .addr = P(&ts), .len = 1, .off = 3, .opflags = 64, .data = 1});
    CHECK(enter(r, 1, 3) == 1);
    CHECK(next(r, 1, -ETIME, MORE) && next(r, 1, -ETIME, MORE) && next(r, 1, -ETIME, 0));
    // A full ring ends the request instead of piling up completions.
    struct ring small;
    int e = eventfd(0, EFD_NONBLOCK);
    CHECK(!ring_open(&small, 2, 8, 2));
    push(&small, (struct sqe){.op = 6, .fd = e, .len = 1, .opflags = POLLIN, .data = 1});
    CHECK(enter(&small, 1, 0) == 1);
    for (int i = 0; i < 5; i++) {
        CHECK(!eventfd_write(e, 1));
        enter(&small, 0, 0);
    }
    CHECK(next(&small, 1, POLLIN, MORE) && next(&small, 1, POLLIN, MORE) && next(&small, 1, POLLIN, 0) && !ready(&small));
    ring_close(&small);
    close(e);
    return 0;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    struct ring r;
    long before = 0;
    for (int i = 0; i < 2; i++) {
        CHECK(!ring_open(&r, 8, 0, 0));
        CHECK(!accepts(&r) && !receives(&r) && !messages(&r) && !polls(&r) && !loops() && !limits(&r));
        ring_close(&r);
        if (!i)
            before = syscall(10000);
    }
    CHECK(syscall(10000) == before);
    puts("uring_multishot ok");
    return 0;
}
