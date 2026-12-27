// NETLINK_ROUTE without a NIC. btop frees getifaddrs' result even when the
// call fails, so it must succeed. Also checks names, errors and framing.
#include "unix.h"
#include <ifaddrs.h>
#include <net/if.h>
#include <poll.h>
#include <unistd.h>

// The musl sysroot has no linux/ headers. These are the uapi layouts.
struct nlmsghdr {
    unsigned nlmsg_len;
    unsigned short nlmsg_type, nlmsg_flags;
    unsigned nlmsg_seq, nlmsg_pid;
};
struct nlmsgerr {
    int error;
    struct nlmsghdr msg;
};
struct sockaddr_nl {
    unsigned short nl_family, nl_pad;
    unsigned nl_pid, nl_groups;
};
struct rtgenmsg {
    unsigned char rtgen_family;
};
enum { NETLINK_ROUTE = 0, NETLINK_AUDIT = 9 };
enum { NLM_F_REQUEST = 1, NLM_F_MULTI = 2, NLM_F_ACK = 4, NLM_F_DUMP = 0x300 };
enum { NLMSG_NOOP = 1, NLMSG_ERROR = 2, NLMSG_DONE = 3 };
enum { RTM_NEWLINK = 16, RTM_GETLINK = 18, RTM_NEWADDR = 20, RTM_GETROUTE = 26 };

struct request {
    struct nlmsghdr h;
    struct rtgenmsg g;
};
static union {
    struct nlmsghdr h;
    char data[8192];
} u;

static struct request make(int type, int flags, int seq)
{
    return (struct request){{sizeof(struct request), type, flags, seq, 0}, {0}};
}
static int error(int fd, struct request r)
{
    assert(send(fd, &r, sizeof r, 0) == sizeof r);
    assert(recv(fd, &u, sizeof u, MSG_DONTWAIT) >= (int)(sizeof u.h + sizeof(struct nlmsgerr)));
    assert(u.h.nlmsg_type == NLMSG_ERROR && u.h.nlmsg_seq == r.h.nlmsg_seq);
    return ((struct nlmsgerr *)(&u.h + 1))->error;
}

int main(void)
{
    struct ifaddrs *list = (void *)1;
    for (int i = 0; i < 100; i++) {
        assert(!getifaddrs(&list));
        assert(list && !strcmp(list->ifa_name, "lo") && !list->ifa_next);
        assert(list->ifa_addr && list->ifa_addr->sa_family == AF_PACKET);
        assert(list->ifa_flags & IFF_LOOPBACK);
        freeifaddrs(list);
    }
    struct if_nameindex *names = if_nameindex();
    assert(names && names[0].if_index == 1 && !strcmp(names[0].if_name, "lo") && !names[1].if_index);
    if_freenameindex(names);

    FAIL(socket(AF_NETLINK, SOCK_STREAM, NETLINK_ROUTE), ESOCKTNOSUPPORT);
    FAIL(socket(AF_NETLINK, SOCK_RAW, NETLINK_AUDIT), EPROTONOSUPPORT);
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    int other = socket(AF_NETLINK, SOCK_DGRAM, NETLINK_ROUTE);
    assert(fd >= 0 && other >= 0);
    struct sockaddr_nl a = {.nl_family = AF_NETLINK}, b = a, from;
    a.nl_groups = 1;
    FAIL(bind(fd, (void *)&a, sizeof a), EOPNOTSUPP);
    a.nl_groups = 0;
    FAIL(bind(fd, (void *)&a, 4), EINVAL);
    FAIL(bind(fd, (void *)8, sizeof a), EFAULT);
    assert(!bind(fd, (void *)&a, sizeof a));
    socklen_t n = sizeof a;
    assert(!getsockname(fd, (void *)&a, &n) && n == sizeof a && a.nl_family == AF_NETLINK);
    assert(a.nl_pid == (unsigned)getpid());
    FAIL(bind(other, (void *)&a, sizeof a), EADDRINUSE);
    assert(!bind(other, (void *)&b, sizeof b));
    n = sizeof b;
    assert(!getsockname(other, (void *)&b, &n) && b.nl_pid && b.nl_pid != a.nl_pid);
    FAIL(listen(fd, 1), EOPNOTSUPP);

    struct pollfd p = {fd, POLLIN | POLLOUT, 0};
    assert(poll(&p, 1, 0) == 1 && p.revents == POLLOUT);
    FAIL(recv(fd, &u, sizeof u, MSG_DONTWAIT), EAGAIN);
    struct request r = make(RTM_GETLINK, NLM_F_REQUEST | NLM_F_DUMP, 77);
    FAIL(sendto(fd, &r, sizeof r, 0, (void *)&a, sizeof a), ECONNREFUSED);
    FAIL(send(fd, (void *)8, sizeof r, 0), EFAULT);
    a.nl_pid = 0;
    assert(sendto(fd, &r, sizeof r, 0, (void *)&a, sizeof a) == sizeof r);
    assert(poll(&p, 1, 0) == 1 && p.revents == (POLLIN | POLLOUT));

    // PEEK with TRUNC reports the full datagram, then a short read drops it.
    int full = recv(fd, &u, 1, MSG_PEEK | MSG_TRUNC);
    assert(full > (int)sizeof r);
    n = sizeof from;
    assert(recvfrom(fd, &u, sizeof u, 0, (void *)&from, &n) == full);
    assert(n == sizeof from && from.nl_family == AF_NETLINK && !from.nl_pid);
    assert(u.h.nlmsg_type == RTM_NEWLINK && u.h.nlmsg_flags & NLM_F_MULTI);
    assert(u.h.nlmsg_seq == 77 && u.h.nlmsg_pid == (unsigned)getpid());
    assert(recv(fd, &u, sizeof u, 0) == 20 && u.h.nlmsg_type == NLMSG_DONE);

    assert(error(fd, make(RTM_NEWADDR, NLM_F_REQUEST, 3)) == -EOPNOTSUPP);
    assert(error(fd, make(RTM_GETROUTE, NLM_F_REQUEST | NLM_F_DUMP, 4)) == -EOPNOTSUPP);
    assert(error(fd, make(NLMSG_NOOP, NLM_F_REQUEST | NLM_F_ACK, 5)) == 0);
    // Bad lengths are dropped without a reply, as on Linux.
    r.h.nlmsg_len = 1 << 20;
    assert(send(fd, &r, sizeof r, 0) == sizeof r);
    r.h.nlmsg_len = 3;
    assert(send(fd, &r, sizeof r, 0) == sizeof r && send(fd, &r, 5, 0) == 5);
    FAIL(recv(fd, &u, sizeof u, MSG_DONTWAIT), EAGAIN);

    // Unread replies are bounded.
    r = make(RTM_GETLINK, NLM_F_REQUEST | NLM_F_DUMP, 9);
    int sent = 0;
    while (send(fd, &r, sizeof r, 0) == sizeof r)
        assert(++sent < 10000);
    assert(errno == ENOBUFS && sent > 10);
    close(fd);
    close(other);
    puts("netlink ok");
}
