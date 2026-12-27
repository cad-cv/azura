// IPv4 guest fixtures. host() addresses the QEMU user-mode gateway.
// loop() uses the kernel loopback netif.
#pragma once
#include "unix.h"
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/epoll.h>
#include <pthread.h>
#include <netdb.h>

static inline struct sockaddr_in host(int port)
{
    return (struct sockaddr_in){
        .sin_family = AF_INET, .sin_addr.s_addr = inet_addr("10.0.2.2"), .sin_port = htons(port)};
}
static inline struct sockaddr_in loop(int port)
{
    struct sockaddr_in a = host(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return a;
}
static inline int sock(int type)
{
    int fd = socket(AF_INET, type, 0);
    assert(fd >= 0);
    return fd;
}
static inline int server(struct sockaddr_in a, int n)
{
    int s = sock(SOCK_STREAM);
    assert(!bind(s, SA(a), sizeof a) && !listen(s, n));
    return s;
}
static inline int dial(struct sockaddr_in a)
{
    int s = sock(SOCK_STREAM);
    assert(!connect(s, SA(a), sizeof a));
    return s;
}
static inline int option(int fd, int level, int opt)
{
    int v = -1;
    socklen_t n = sizeof v;
    assert(!getsockopt(fd, level, opt, &v, &n) && n == sizeof v);
    return v;
}
static inline void full(int fd, void *buf, size_t n, int send)
{
    while (n) {
        ssize_t r = send ? write(fd, buf, n) : read(fd, buf, n);
        assert(r > 0);
        n -= r;
        buf = (char *)buf + r;
    }
}
