// IP_RECVERR and IPV6_RECVERR: port unreachable errors from loopback on UDP
// sockets, plus the plain ECONNREFUSED of connected UDP.
#include "inet.h"
#include <netinet/icmp6.h>
#include <netinet/ip_icmp.h>

// From linux/errqueue.h, which musl does not ship.
struct sock_extended_err {
    uint32_t ee_errno;
    uint8_t ee_origin, ee_type, ee_code, ee_pad;
    uint32_t ee_info, ee_data;
};
#define SO_EE_ORIGIN_ICMP 2
#define SO_EE_ORIGIN_ICMP6 3
#define SO_EE_OFFENDER(e) ((void *)((e) + 1))

static char big[4000];

static void failed(int fd)
{
    struct pollfd p = {fd, 0, 0};
    assert(poll(&p, 1, 3000) == 1 && p.revents == POLLERR);
}
// Reads one entry sent to port and checks everything Linux reports.
static void entry(int fd, int v6, int port, size_t sent)
{
    struct sockaddr_in6 name;
    char data[2000], control[128];
    struct iovec v = {data, sizeof data};
    struct msghdr h = {.msg_name = &name, .msg_namelen = sizeof name, .msg_iov = &v, .msg_iovlen = 1,
                       .msg_control = control, .msg_controllen = sizeof control};
    ssize_t n = recvmsg(fd, &h, MSG_ERRQUEUE);
    assert(n >= 0 && (size_t)n <= sent && h.msg_flags == MSG_ERRQUEUE);
    assert(!memcmp(data, big, n) && ntohs(name.sin6_port) == port);
    assert(name.sin6_family == (v6 ? AF_INET6 : AF_INET));
    struct cmsghdr *c = CMSG_FIRSTHDR(&h);
    assert(c && c->cmsg_level == (v6 ? IPPROTO_IPV6 : IPPROTO_IP));
    assert(c->cmsg_type == (v6 ? IPV6_RECVERR : IP_RECVERR));
    assert(h.msg_controllen == CMSG_ALIGN(c->cmsg_len));
    struct sock_extended_err *e = (void *)CMSG_DATA(c);
    assert(e->ee_errno == ECONNREFUSED && !e->ee_info);
    if (v6) {
        struct sockaddr_in6 *from = (void *)SO_EE_OFFENDER(e);
        assert(c->cmsg_len == CMSG_LEN(sizeof *e + sizeof *from));
        assert(e->ee_origin == SO_EE_ORIGIN_ICMP6 && e->ee_type == ICMP6_DST_UNREACH);
        assert(e->ee_code == ICMP6_DST_UNREACH_NOPORT);
        assert(from->sin6_family == AF_INET6 && IN6_IS_ADDR_LOOPBACK(&from->sin6_addr));
    } else {
        struct sockaddr_in *from = (void *)SO_EE_OFFENDER(e);
        assert(c->cmsg_len == CMSG_LEN(sizeof *e + sizeof *from));
        assert(e->ee_origin == SO_EE_ORIGIN_ICMP && e->ee_type == ICMP_DEST_UNREACH);
        assert(e->ee_code == ICMP_PORT_UNREACH && from->sin_family == AF_INET);
        assert(from->sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    }
}
static void udp(int v6)
{
    struct sockaddr_in6 six = {.sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT,
                               .sin6_port = htons(19997)};
    struct sockaddr_in four = loop(19997);
    void *to = v6 ? (void *)&six : (void *)&four;
    in_port_t *port = v6 ? &six.sin6_port : &four.sin_port;
    socklen_t len = v6 ? sizeof six : sizeof four;
    int level = v6 ? IPPROTO_IPV6 : IPPROTO_IP, name = v6 ? IPV6_RECVERR : IP_RECVERR, on = 1, off = 0;
    int fd = socket(v6 ? AF_INET6 : AF_INET, SOCK_DGRAM, 0);
    char b[8];
    assert(fd >= 0 && !option(fd, level, name));
    FAIL(recv(fd, b, 8, MSG_ERRQUEUE), EAGAIN);
    // Without the option an unconnected socket hears nothing.
    struct pollfd p = {fd, POLLIN, 0};
    assert(sendto(fd, big, 1, 0, to, len) == 1 && !poll(&p, 1, 100));
    assert(!setsockopt(fd, level, name, &on, 4) && option(fd, level, name) == 1);
    // Two errors in order. SO_ERROR follows the queue, POLLERR stays until it is empty.
    assert(sendto(fd, big, 1, 0, to, len) == 1);
    failed(fd);
    assert(option(fd, SOL_SOCKET, SO_ERROR) == ECONNREFUSED && !option(fd, SOL_SOCKET, SO_ERROR));
    *port = htons(19996);
    assert(sendto(fd, big, sizeof big, 0, to, len) == sizeof big);
    usleep(50000);
    failed(fd);
    entry(fd, v6, 19997, 1);
    failed(fd);
    entry(fd, v6, 19996, sizeof big);
    p.events = 0;
    assert(!poll(&p, 1, 0));
    FAIL(recv(fd, b, 8, MSG_ERRQUEUE), EAGAIN);
    // IPv6 quotes enough to fill a short buffer.
    assert(sendto(fd, big, sizeof big, 0, to, len) == sizeof big);
    failed(fd);
    assert(recv(fd, b, 8, MSG_ERRQUEUE | MSG_TRUNC) == (v6 ? 8 : 0));
    // Clearing the option empties the queue. The pending error stays.
    assert(sendto(fd, big, 1, 0, to, len) == 1);
    failed(fd);
    assert(!setsockopt(fd, level, name, &off, 4));
    FAIL(recv(fd, b, 8, MSG_ERRQUEUE), EAGAIN);
    FAIL(recv(fd, b, 8, 0), ECONNREFUSED);
    // A connected socket learns about hard errors without the option.
    assert(!connect(fd, to, len) && send(fd, big, 1, 0) == 1);
    FAIL(recv(fd, b, 8, 0), ECONNREFUSED);
    assert(send(fd, big, 1, 0) == 1);
    failed(fd);
    FAIL(send(fd, big, 1, 0), ECONNREFUSED);
    close(fd);
}
static void many(void)
{
    struct sockaddr_in to = loop(19995);
    int fd = sock(SOCK_DGRAM), on = 1, n = 0;
    char b[8];
    assert(!setsockopt(fd, IPPROTO_IP, IP_RECVERR, &on, 4));
    for (int i = 0; i < 200; i++) {
        ssize_t r = sendto(fd, big, 8, 0, SA(to), sizeof to);
        assert(r == 8 || errno == ECONNREFUSED);
    }
    failed(fd);
    usleep(50000);
    while (recv(fd, b, 8, MSG_ERRQUEUE) >= 0)
        n++;
    assert(errno == EAGAIN && n > 0 && n <= 64);
    // Entries left behind are freed with the socket.
    assert(sendto(fd, big, 8, 0, SA(to), sizeof to) == 8);
    failed(fd);
    close(fd);
}
int main(void)
{
    memset(big, 'e', sizeof big);
    int t = sock(SOCK_STREAM), on = 1;
    assert(!setsockopt(t, IPPROTO_IP, IP_RECVERR, &on, 4));
    close(t);
    udp(0);
    udp(1);
    many();
    puts("inetrecverr ok");
}
