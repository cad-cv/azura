// Edge-triggered epoll over TCP and UDP loopback: accept, data, room after
// a full buffer, half close and connect. Expectations match Linux.
#include "unix.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/epoll.h>

static int ep;

static void watch(int fd, uint32_t events)
{
    struct epoll_event e = {.events = events | EPOLLET, .data.fd = fd};
    assert(!epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e));
}

static uint32_t next(int fd, int ms)
{
    struct epoll_event e;
    int n = epoll_wait(ep, &e, 1, ms);
    assert(n >= 0 && (!n || e.data.fd == fd));
    return n ? e.events : 0;
}

int main(void)
{
    alarm(25);
    static char block[65536];
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof a;
    int l = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0), c[2];
    ep = epoll_create1(0);
    assert(!bind(l, SA(a), sizeof a) && !listen(l, 8) && !getsockname(l, SA(a), &len));
    watch(l, EPOLLIN);
    assert(!next(l, 0));
    for (int i = 0; i < 2; i++) {
        c[i] = socket(AF_INET, SOCK_STREAM, 0);
        assert(!connect(c[i], SA(a), sizeof a));
        assert(next(l, 2000) == EPOLLIN && !next(l, 0));
    }
    int s = accept4(l, NULL, NULL, SOCK_NONBLOCK), other = accept(l, NULL, NULL);
    assert(s >= 0 && other >= 0 && !next(l, 0));

    watch(s, EPOLLIN | EPOLLRDHUP);
    assert(!next(s, 0) && write(c[0], "ab", 2) == 2 && next(s, 2000) == EPOLLIN && !next(s, 0));
    assert(read(s, block, 1) == 1 && !next(s, 0));
    assert(write(c[0], "c", 1) == 1 && next(s, 2000) == EPOLLIN && read(s, block, 9) == 2);
    assert(!next(s, 50) && !shutdown(c[0], SHUT_WR));
    assert(next(s, 2000) == (EPOLLIN | EPOLLRDHUP) && !next(s, 0));
    // Fill towards c[0], then drain there.
    struct epoll_event e = {.events = EPOLLOUT | EPOLLET, .data.fd = s};
    assert(!epoll_ctl(ep, EPOLL_CTL_MOD, s, &e));
    assert(next(s, 0) == EPOLLOUT && !next(s, 0));
    long sent = 0, n;
    for (int idle = 0; idle < 3;) {
        while ((n = write(s, block, sizeof block)) > 0)
            sent += n, idle = 0;
        assert(errno == EAGAIN);
        usleep(20000);
        idle++;
    }
    while (next(s, 0)) {}
    // Probes of the closed window may free a few bytes. That is no room yet.
    for (int i = 0; i < 25; i++) {
        usleep(100000);
        assert(!next(s, 0));
    }
    fcntl(c[0], F_SETFL, O_NONBLOCK);
    for (int idle = 0; idle < 20;)
        if ((n = read(c[0], block, sizeof block)) > 0)
            sent -= n, idle = 0;
        else
            usleep(10000), idle++;
    assert(!sent);
    assert(next(s, 2000) == EPOLLOUT);
    assert(!next(s, 0));
    close(s);
    close(c[0]);
    close(c[1]);
    close(other);
    close(l);

    // Nonblocking connect to a closed port ends in an error edge.
    s = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    FAIL(connect(s, SA(a), sizeof a), EINPROGRESS);
    watch(s, EPOLLOUT);
    assert((next(s, 2000) & (EPOLLERR | EPOLLHUP)) == (EPOLLERR | EPOLLHUP) && !next(s, 0));
    close(s);

    int u = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    a.sin_port = 0;
    assert(!bind(u, SA(a), sizeof a) && !getsockname(u, SA(a), &len));
    watch(u, EPOLLIN);
    for (int i = 0; i < 3; i++) {
        assert(sendto(u, "x", 1, 0, SA(a), sizeof a) == 1);
        assert(next(u, 2000) == EPOLLIN && !next(u, 0));
    }
    // Batches work on internet sockets too.
    struct iovec v[2] = {{block, 4}, {block + 4, 5}};
    struct mmsghdr m[4] = {0};
    for (int i = 0; i < 4; i++)
        m[i].msg_hdr = (struct msghdr){.msg_name = &a, .msg_namelen = sizeof a, .msg_iov = &v[i % 2], .msg_iovlen = 1};
    assert(sendmmsg(u, m, 4, 0) == 4 && m[1].msg_len == 5);
    usleep(50000);
    struct sockaddr_in from[7];
    struct mmsghdr r[7] = {0};
    for (int i = 0; i < 7; i++)
        r[i].msg_hdr = (struct msghdr){.msg_name = &from[i], .msg_namelen = sizeof a, .msg_iov = &v[1], .msg_iovlen = 1};
    assert(recvmmsg(u, r, 7, MSG_DONTWAIT, NULL) == 7 && r[2].msg_len == 1 && r[6].msg_len == 5);
    assert(from[6].sin_port == a.sin_port && from[6].sin_addr.s_addr == a.sin_addr.s_addr);
    close(u);
    close(ep);
    puts("inetedge ok");
}
