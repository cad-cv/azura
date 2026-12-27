// Serve deterministic A records and NXDOMAIN without upstream access.
// Force musl to retry a truncated response over a loopback TCP stream.
#include "inet.h"

static int answer(unsigned char *buf, int n, int mode)
{
    assert(n > 16 && buf[5] == 1);
    buf[2] = mode == 1 ? 0x83 : 0x81;
    buf[3] = mode == 2 ? 0x83 : 0x80;
    if (mode)
        return n;
    buf[7] = 1;
    static const unsigned char rr[] = {192, 12, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 10, 0, 2, 2};
    memcpy(buf + n, rr, sizeof rr);
    return n + sizeof rr;
}
static void dns(int u, int l)
{
    for (int j = 0; j < 3; j++) {
        unsigned char buf[1024];
        struct sockaddr_in a;
        socklen_t len = 16;
        int n = recvfrom(u, buf, 512, 0, SA(a), &len);
        n = answer(buf, n, j);
        assert(sendto(u, buf, n, 0, SA(a), 16) == n);
        if (j == 1) {
            int fd = accept(l, NULL, NULL);
            assert(fd >= 0);
            uint16_t size;
            full(fd, &size, 2, 0);
            n = ntohs(size);
            assert(n < 512);
            full(fd, buf, n, 0);
            n = answer(buf, n, 0);
            size = htons(n);
            full(fd, &size, 2, 1);
            full(fd, buf, n, 1);
            close(fd);
        }
    }
}
static void resolve(const char *name, const char *ip)
{
    struct addrinfo h = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM}, *r;
    int rc = getaddrinfo(name, "http", &h, &r);
    if (!ip) {
        assert(rc == EAI_NONAME);
        return;
    }
    assert(!rc);
    struct sockaddr_in *a = (void *)r->ai_addr;
    assert(a->sin_addr.s_addr == inet_addr(ip) && ntohs(a->sin_port) == 80);
    freeaddrinfo(r);
}
int main(void)
{
    resolve("localhost", "127.0.0.1");
    const char *path = "/etc/resolv.conf";
    char old[128] = {0};
    int f = open(path, O_RDWR);
    int n = read(f, old, sizeof old - 1);
    assert(n > 0 && strstr(old, "nameserver 10.0.2.3\n"));
    const char dnsline[] = "nameserver 127.0.0.1\n";
    assert(pwrite(f, dnsline, sizeof dnsline - 1, 0) == sizeof dnsline - 1);
    struct sockaddr_in a = loop(53);
    int u = sock(SOCK_DGRAM), l = server(a, 1);
    assert(!bind(u, SA(a), 16));
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        dns(u, l);
        _exit(0);
    }
    close(u);
    close(l);
    struct hostent *he = gethostbyname("echo.test");
    assert(he && !memcmp(he->h_addr, "\012\000\002\002", 4));
    resolve("truncated.test", "10.0.2.2");
    resolve("absent.test", NULL);
    reap(child);
    assert(pwrite(f, old, n, 0) == n);
    close(f);
    puts("inetdns ok");
}
