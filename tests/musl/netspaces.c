// A second network namespace: its own loopback, set up through netlink as
// bubblewrap does, and ports that do not mix with those of the first one.
#include "ns.h"
#include <arpa/inet.h>
#include <net/if.h>
#include <ifaddrs.h>
#include <sys/socket.h>
#define RTM_NEWLINK 16
#define RTM_NEWADDR 20
struct nlmsghdr { unsigned nlmsg_len; unsigned short nlmsg_type, nlmsg_flags; unsigned nlmsg_seq, nlmsg_pid; };
struct nlmsgerr { int error; struct nlmsghdr msg; };
struct ifinfomsg { unsigned char family, pad; unsigned short type; int ifi_index; unsigned ifi_flags, ifi_change; };
struct ifaddrmsg { unsigned char ifa_family, ifa_prefixlen, flags, ifa_scope; unsigned ifa_index; };

static int make(int type, unsigned ip, int port)
{
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(ip)};
    int s = socket(AF_INET, type, 0);
    CHECK(s >= 0 && !bind(s, (void *)&a, sizeof a) && (type != SOCK_STREAM || !listen(s, 4)));
    return s;
}
static int dial(int type, int port)
{
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int s = socket(AF_INET, type, 0);
    CHECK(s >= 0);
    if (!connect(s, (void *)&a, sizeof a))
        return s;
    int e = errno;
    close(s);
    errno = e;
    return -1;
}
static void request(int type, unsigned change)
{
    struct { struct nlmsghdr h; union { struct ifinfomsg link; struct ifaddrmsg addr; }; char attr[32]; } q = {0};
    struct { struct nlmsghdr h; struct nlmsgerr e; } r;
    int s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, 0);
    q.h = (struct nlmsghdr){.nlmsg_type = type, .nlmsg_flags = 5 /* REQUEST and ACK */, .nlmsg_seq = 1};
    if (type == RTM_NEWADDR) {
        q.addr = (struct ifaddrmsg){.ifa_family = AF_INET, .ifa_prefixlen = 8, .ifa_scope = 254, .ifa_index = 1};
        q.h.nlmsg_len = sizeof q.h + sizeof q.addr;
    } else {
        q.link = (struct ifinfomsg){.ifi_index = 1, .ifi_flags = change, .ifi_change = change};
        q.h.nlmsg_len = sizeof q.h + sizeof q.link;
    }
    CHECK(send(s, &q, q.h.nlmsg_len, 0) == q.h.nlmsg_len && recv(s, &r, sizeof r, 0) >= (int)sizeof r.h + 4);
    CHECK(r.h.nlmsg_type == 2 && !r.e.error);
    close(s);
}

static void inside(void)
{
    char b[8];
    FAILS(dial(SOCK_STREAM, 80), ENETUNREACH); // still down
    request(RTM_NEWADDR, 0);
    request(RTM_NEWLINK, IFF_UP);
    FAILS(dial(SOCK_STREAM, 80), ECONNREFUSED); // the outer server is not here
    int l = make(SOCK_STREAM, INADDR_ANY, 80), c = dial(SOCK_STREAM, 80);
    CHECK(c >= 0);
    struct sockaddr_in a;
    socklen_t n = sizeof a;
    int s = accept(l, (void *)&a, &n);
    CHECK(s >= 0 && a.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    CHECK(!getsockname(s, (void *)&a, &n) && a.sin_addr.s_addr == htonl(INADDR_LOOPBACK) && a.sin_port == htons(80));
    CHECK(write(c, "inner", 5) == 5 && read(s, b, 8) == 5 && !memcmp(b, "inner", 5) && !close(c) && !read(s, b, 8));
    close(s);
    close(l);
    int u = make(SOCK_DGRAM, INADDR_LOOPBACK, 53), d = dial(SOCK_DGRAM, 53);
    CHECK(d >= 0 && write(d, "x", 1) == 1 && recvfrom(u, b, 8, 0, (void *)&a, &n) == 1);
    CHECK(sendto(u, "yy", 2, 0, (void *)&a, n) == 2 && read(d, b, 8) == 2);
    close(u);
    close(d);
    a = (struct sockaddr_in){.sin_family = AF_INET, .sin_port = htons(80), .sin_addr.s_addr = htonl(0x0a000202)};
    s = socket(AF_INET, SOCK_STREAM, 0);
    FAILS(connect(s, (void *)&a, sizeof a), ENETUNREACH);
    close(s);
    FAILS(socket(AF_INET6, SOCK_STREAM, 0), EAFNOSUPPORT);
    struct ifaddrs *list;
    CHECK(!getifaddrs(&list));
    for (struct ifaddrs *i = list; i; i = i->ifa_next)
        CHECK(!strcmp(i->ifa_name, "lo"));
    freeifaddrs(list);
    CHECK(strstr(slurp("/proc/net/dev"), "lo:") && !strstr(text, "eth0"));
}

int main(void)
{
    char b[8];
    int l = make(SOCK_STREAM, INADDR_ANY, 80), u = make(SOCK_DGRAM, INADDR_ANY, 53);
    for (int i = 0; i < 3; i++)
        CHILD(CLONE_NEWNET, inside());
    CHILD(CLONE_NEWUSER | CLONE_NEWNET, inside());
    FAILS(recv(u, b, 8, MSG_DONTWAIT), EAGAIN);
    // Traffic outside goes on as before.
    int c = dial(SOCK_STREAM, 80), s = accept(l, NULL, NULL);
    CHECK(c >= 0 && s >= 0 && write(c, "out", 3) == 3 && read(s, b, 8) == 3);
    FAILS(bind(socket(AF_INET, SOCK_STREAM, 0), (void *)&(struct sockaddr_in){.sin_family = AF_INET, .sin_port = htons(80)}, 16), EADDRINUSE);
    puts("netspaces ok");
}
