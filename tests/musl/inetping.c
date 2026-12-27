// ICMP echo over raw and unprivileged ping sockets, against the QEMU gateway
// and loopback. Covers identifiers, large echoes, errors, filter and options.
#include "inet.h"
#include <net/if.h>
#include <netinet/ip.h>
#include <netinet/ip_icmp.h>

static unsigned checksum(const void *data, size_t n)
{
    const unsigned char *p = data;
    unsigned sum = 0;
    for (size_t i = 0; i < n; i++)
        sum += i & 1 ? p[i] : p[i] << 8;
    while (sum >> 16)
        sum = (sum & 65535) + (sum >> 16);
    return sum ^ 65535;
}
static int icmp(int type)
{
    int fd = socket(AF_INET, type, IPPROTO_ICMP);
    assert(fd >= 0);
    return fd;
}
static void request(unsigned char *p, size_t n, int id)
{
    for (size_t i = 0; i < n; i++)
        p[i] = i * 7;
    p[0] = 8;
    p[1] = p[2] = p[3] = 0;
    p[4] = id >> 8;
    p[5] = id;
    unsigned sum = checksum(p, n);
    p[2] = sum >> 8;
    p[3] = sum;
}
static int ready(int fd, int ms)
{
    struct pollfd p = {fd, POLLIN, 0};
    return poll(&p, 1, ms) == 1;
}
static unsigned char out[8008], in[8100];

static void ping(struct sockaddr_in to, size_t n)
{
    int fd = icmp(SOCK_DGRAM), other = icmp(SOCK_DGRAM), one = 1;
    assert(option(fd, SOL_SOCKET, SO_TYPE) == SOCK_DGRAM);
    assert(option(fd, SOL_SOCKET, SO_PROTOCOL) == IPPROTO_ICMP);
    assert(!setsockopt(fd, IPPROTO_IP, IP_RECVTTL, &one, 4));
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(4242)};
    assert(!bind(fd, SA(a), sizeof a));
    FAIL(bind(other, SA(a), sizeof a), EADDRINUSE);
    // The kernel must replace this identifier and the stale checksum.
    request(out, n, 1);
    out[2] ^= 255;
    assert(sendto(fd, out, n, 0, SA(to), sizeof to) == (ssize_t)n);
    assert(ready(fd, 3000) && !ready(other, 0));
    char control[64];
    struct iovec v = {in, sizeof in};
    struct msghdr h = {.msg_name = &a, .msg_namelen = sizeof a, .msg_iov = &v, .msg_iovlen = 1,
                       .msg_control = control, .msg_controllen = sizeof control};
    assert(recvmsg(fd, &h, 0) == (ssize_t)n && a.sin_addr.s_addr == to.sin_addr.s_addr);
    assert(!in[0] && !in[1] && !checksum(in, n));
    assert((in[4] << 8 | in[5]) == 4242 && !memcmp(in + 6, out + 6, n - 6));
    struct cmsghdr *c = CMSG_FIRSTHDR(&h);
    assert(c && c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_TTL);
    assert(*(int *)CMSG_DATA(c) > 0 && *(int *)CMSG_DATA(c) < 256);
    // A connected socket gets its own identifier and can use write and read.
    assert(!connect(other, SA(to), sizeof to));
    assert(write(other, out, 64) == 64 && ready(other, 3000) && !ready(fd, 0));
    assert(read(other, in, sizeof in) == 64 && (in[4] << 8 | in[5]) != 4242);
    socklen_t len = sizeof a;
    assert(!getsockname(other, SA(a), &len) && ntohs(a.sin_port) == (in[4] << 8 | in[5]));
    out[0] = 0;
    FAIL(write(other, out, 64), EINVAL);
    FAIL(write(other, out, 7), EINVAL);
    close(fd);
    close(other);
}
static void raw(void)
{
    int fd = icmp(SOCK_RAW);
    struct sockaddr_in to = host(0);
    assert(option(fd, SOL_SOCKET, SO_TYPE) == SOCK_RAW);
    assert(!setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, "eth0", 5));
    FAIL(setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, "eth9", 5), ENODEV);
    request(out, 3008, 77);
    assert(sendto(fd, out, 3008, 0, SA(to), sizeof to) == 3008 && ready(fd, 3000));
    assert(read(fd, in, sizeof in) == 3028 && in[0] >> 4 == 4 && in[9] == IPPROTO_ICMP);
    assert(!in[20] && in[25] == 77 && !memcmp(in + 26, out + 6, 3002));
    // The device binding hides loopback traffic until it is removed.
    int u = sock(SOCK_DGRAM);
    to = loop(19999);
    assert(sendto(u, "x", 1, 0, SA(to), sizeof to) == 1 && !ready(fd, 200));
    assert(!setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, "", 0));
    assert(sendto(u, "x", 1, 0, SA(to), sizeof to) == 1 && ready(fd, 3000));
    assert(read(fd, in, sizeof in) >= 48 && in[20] == ICMP_DEST_UNREACH && in[21] == 3);
    int mask = 1 << ICMP_DEST_UNREACH;
    assert(!setsockopt(fd, SOL_RAW, 1, &mask, 4) && option(fd, SOL_RAW, 1) == mask);
    assert(sendto(u, "x", 1, 0, SA(to), sizeof to) == 1 && !ready(fd, 200));
    close(u);
    close(fd);
}
int main(void)
{
    assert(if_nametoindex("eth0") == 2 && if_nametoindex("lo") == 1);
    ping(host(0), 64);
    ping(host(0), 3008);
    ping(loop(0), 64);
    ping(loop(0), 8008);
    raw();
    puts("inetping ok");
}
