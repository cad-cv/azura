// Dual-stack boots exercise native IPv6 TCP/UDP and IPv4 fragmentation.
// Host echo checks both fragmentation on output and reassembly on input.
#include "inet.h"

static struct sockaddr_in6 local6(int port)
{
    return (struct sockaddr_in6){
        .sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT, .sin6_port = htons(port)};
}
static void tcp6(void)
{
    int l = socket(AF_INET6, SOCK_STREAM, 0), c = socket(AF_INET6, SOCK_STREAM, 0);
    assert(l >= 0 && c >= 0);
    struct sockaddr_in6 a = local6(18190), src;
    assert(!bind(l, SA(a), sizeof a) && !listen(l, 4));
    assert(!connect(c, SA(a), sizeof a));
    socklen_t len = sizeof src;
    int p = accept(l, SA(src), &len);
    assert(p >= 0 && len == sizeof src && src.sin6_family == AF_INET6 &&
           IN6_IS_ADDR_LOOPBACK(&src.sin6_addr));
    assert(!getpeername(c, SA(src), &len) && !memcmp(&src, &a, sizeof a));
    assert(write(c, "v6", 2) == 2 && !shutdown(c, SHUT_WR));
    char b[2];
    assert(read(p, b, 2) == 2 && !memcmp(b, "v6", 2) && read(p, b, 2) == 0);
    close(c);
    close(p);
    close(l);
}
static void udp6(void)
{
    int u = socket(AF_INET6, SOCK_DGRAM, 0), c = socket(AF_INET6, SOCK_DGRAM, 0);
    struct sockaddr_in6 a = local6(18191), peer;
    assert(u >= 0 && c >= 0 && !bind(u, SA(a), sizeof a));
    assert(!connect(c, SA(a), sizeof a));
    assert(send(c, "six", 3, 0) == 3);
    socklen_t len = sizeof peer;
    char b[3];
    assert(recvfrom(u, b, 3, 0, SA(peer), &len) == 3 && len == sizeof peer && !memcmp(b, "six", 3));
    assert(IN6_IS_ADDR_LOOPBACK(&peer.sin6_addr));
    assert(sendto(u, b, 3, 0, SA(peer), len) == 3 && read(c, b, 3) == 3);
    close(c);
    close(u);
}
static void wildcard(void)
{
    for (int only = 0; only <= 1; only++) {
        int l = socket(AF_INET6, SOCK_STREAM, 0);
        assert(l >= 0 && !setsockopt(l, IPPROTO_IPV6, IPV6_V6ONLY, &only, sizeof only));
        assert(option(l, IPPROTO_IPV6, IPV6_V6ONLY) == only);
        struct sockaddr_in6 any = {.sin6_family = AF_INET6, .sin6_port = htons(18200 + only)}, peer;
        assert(!bind(l, SA(any), sizeof any) && !listen(l, 2));
        struct sockaddr_in v4 = loop(18200 + only);
        int c = sock(SOCK_STREAM);
        if (only) {
            FAIL(connect(c, SA(v4), sizeof v4), ECONNREFUSED);
        } else {
            assert(!connect(c, SA(v4), sizeof v4));
            socklen_t len = sizeof peer;
            int p = accept(l, SA(peer), &len);
            assert(p >= 0 && len == sizeof peer && peer.sin6_family == AF_INET6 &&
                   IN6_IS_ADDR_V4MAPPED(&peer.sin6_addr));
            assert(!memcmp(&peer.sin6_addr.s6_addr[12], &v4.sin_addr, 4));
            close(p);
        }
        close(c);
        close(l);
    }
}
int main(void)
{
    wildcard();
    tcp6();
    udp6();
    puts("ipv6 ok");
    fflush(stdout);
    static char out[65508], in[65508];
    int s = sock(SOCK_DGRAM);
    struct sockaddr_in a = host(19080);
    for (unsigned j = 0; j < sizeof out; j++)
        out[j] = j * 13;
    FAIL(sendto(s, out, sizeof out, 0, SA(a), 16), EMSGSIZE);
    for (int n = 1473; n < 10000; n *= 2) {
        assert(sendto(s, out, n, 0, SA(a), 16) == n);
        struct pollfd p = {s, POLLIN, 0};
        assert(poll(&p, 1, 1500) == 1);
        assert(read(s, in, sizeof in) == n && !memcmp(in, out, n));
    }
    close(s);
    puts("inetdual ok");
}
