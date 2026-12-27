// Read-only NETLINK_ROUTE sockets for getifaddrs and if_nameindex. netlink_send
// answers link and address dumps at once into the sender's own receive queue.
// Entry points are in unix.h.
#include <kernel/sysno.h>
#include "internal.h"

struct header {
    uint32_t len;
    uint16_t type, flags;
    uint32_t seq, pid;
};
struct link {
    uint8_t family, pad;
    uint16_t type;
    int index;
    uint32_t flags, change;
};
struct addr {
    uint8_t family, prefix, flags, scope;
    uint32_t index;
};
struct nladdr {
    uint16_t family, pad;
    uint32_t pid, groups;
};
enum { NL_ERROR = 2, NL_DONE = 3, NEWLINK = 16, GETLINK = 18, SETLINK = 19, NEWADDR = 20, GETADDR = 22 };
enum { F_REQUEST = 1, F_MULTI = 2, F_ACK = 4, F_DUMP = 0x300 };

// One reply datagram. Built and queued within a single IRQ-masked SVC.
static _Alignas(4) char reply[4096];
static size_t used, start;

static void append(const void *data, size_t n)
{
    size_t room = (n + 3) & ~3UL;
    if (used + room > sizeof reply)
        __builtin_trap(); // two links and a few addresses always fit
    memset(reply + used, 0, room);
    if (n)
        memcpy(reply + used, data, n);
    used += room;
}

static void begin(const struct header *req, unsigned type, unsigned flags, unsigned port)
{
    struct header h = {0, type, flags, req->seq, port};
    start = used;
    append(&h, sizeof h);
}

static void end(void)
{
    uint32_t len = used - start;
    memcpy(reply + start, &len, sizeof len);
}

static void attr(unsigned type, const void *data, size_t n)
{
    uint16_t head[] = {n + 4, type};
    append(head, sizeof head);
    append(data, n);
}

static void name_addr(struct name *n, unsigned port, unsigned groups)
{
    struct nladdr a = {.family = 16, .pid = port, .groups = groups};
    memcpy(&n->addr, &a, sizeof a);
    n->len = sizeof a;
}

static int queue(struct local *s)
{
    if (s->used + used > (unsigned)s->rcvbuf)
        return -ENOBUFS;
    struct message *m = kmalloc(sizeof *m + used);
    if (!m)
        return -ENOMEM;
    *m = (struct message){.refs = 1, .size = used};
    name_addr(&m->name, 0, 0);
    memcpy(m->data, reply, used);
    if (s->tail)
        s->tail->next = m;
    else
        s->head = m;
    s->tail = m;
    s->used += used;
    s->packets++;
    used = 0;
    unix_edge(s, POLL_IN);
    return 0;
}

// Each family has its own ports.
static struct local *owner(struct local *s, unsigned port)
{
    for (struct local *p = locals; p; p = p->next)
        if (p->netlink && p->uevent == s->uevent && p->net == s->net && p->port == port)
            return p;
    return NULL;
}

// Linux gives a process's first socket its PID and later ones unique IDs.
void netlink_port(struct task *t, struct local *s)
{
    if (!s->port)
    {
        unsigned pid = pid_out(t, t->proc->pid);
        s->port = owner(s, pid) ? 0x80000000u | s->ino : pid;
    }
}

static void link(const struct header *req, unsigned port, bool lo, bool on)
{
    unsigned up = on ? 0x11043 : 0x1002;
    struct link l = {.type = lo ? 772 : 1, .index = lo ? 1 : 2, .flags = !lo ? up : on ? 0x10049 : 8};
    uint32_t mtu = lo ? 65536 : eth.mtu, stats[24] = {0};
    uint8_t mac[6] = {0}, all[6], state = on ? lo ? 0 : 6 : 2;
    memset(all, lo ? 0 : 255, sizeof all);
    if (!lo) {
        memcpy(mac, eth.hwaddr, sizeof mac);
        stats[0] = rx_packets;
        stats[1] = tx_packets;
        stats[2] = rx_bytes;
        stats[3] = tx_bytes;
        stats[7] = tx_drops;
    }
    begin(req, NEWLINK, F_MULTI, port);
    append(&l, sizeof l);
    attr(3, lo ? "lo" : "eth0", lo ? 3 : 5); // IFLA_IFNAME
    attr(1, mac, sizeof mac);                // IFLA_ADDRESS
    attr(2, all, sizeof all);                // IFLA_BROADCAST
    attr(4, &mtu, sizeof mtu);               // IFLA_MTU
    attr(16, &state, sizeof state);          // IFLA_OPERSTATE
    attr(7, stats, sizeof stats);            // IFLA_STATS
    end();
}

static void address4(const struct header *req, unsigned port, bool lo)
{
    uint32_t ip = lo ? lwip_htonl(0x7f000001) : netif_ip4_addr(&eth)->addr;
    uint32_t mask = lo ? 255 : netif_ip4_netmask(&eth)->addr, all = ip | ~mask;
    if (!ip)
        return;
    struct addr a = {2, 0, 0x80, lo ? 254 : 0, lo ? 1 : 2};
    for (uint32_t m = mask; m; m &= m - 1)
        a.prefix++;
    begin(req, NEWADDR, F_MULTI, port);
    append(&a, sizeof a);
    attr(1, &ip, sizeof ip); // IFA_ADDRESS
    attr(2, &ip, sizeof ip); // IFA_LOCAL
    if (!lo)
        attr(4, &all, sizeof all);           // IFA_BROADCAST
    attr(3, lo ? "lo" : "eth0", lo ? 3 : 5); // IFA_LABEL
    end();
}

static void addresses6(const struct header *req, unsigned port)
{
    static const uint8_t loop[16] = {[15] = 1};
    struct addr a = {10, 128, 0x80, 254, 1};
    begin(req, NEWADDR, F_MULTI, port);
    append(&a, sizeof a);
    attr(1, loop, sizeof loop);
    end();
    for (int j = 0; j < LWIP_IPV6_NUM_ADDRESSES; j++) {
        u8_t state = netif_ip6_addr_state(&eth, j);
        if (ip6_addr_isinvalid(state))
            continue;
        const ip6_addr_t *ip = netif_ip6_addr(&eth, j);
        a = (struct addr){10, 64, ip6_addr_isvalid(state) ? 0x80 : 0x40,
                          ip6_addr_islinklocal(ip) ? 253 : 0, 2};
        begin(req, NEWADDR, F_MULTI, port);
        append(&a, sizeof a);
        attr(1, ip->addr, 16);
        end();
    }
}

static int status(struct local *s, const struct header *req, int err)
{
    begin(req, NL_ERROR, 0, s->port);
    append(&err, sizeof err);
    append(req, sizeof *req);
    end();
    return queue(s);
}

// What a container's setup asks for its loopback: up or down, and 127.0.0.1,
// which it has anyway.
static int change(struct task *t, struct local *s, const struct header *req, const char *body, size_t n)
{
    struct link l;
    struct addr a;
    if (!net_capable(t, CAP_NET_ADMIN))
        return -EPERM;
    if (!s->net->slot)
        return -EOPNOTSUPP;
    if (req->type == NEWADDR) {
        if (n < sizeof a)
            return -EINVAL;
        memcpy(&a, body, sizeof a);
        return a.index != 1 ? -ENODEV : a.family == 2 ? 0 : -EOPNOTSUPP;
    }
    if (n < sizeof l)
        return -EINVAL;
    memcpy(&l, body, sizeof l);
    if (l.index != 1)
        return l.index ? -ENODEV : -EOPNOTSUPP;
    if ((l.change ? l.change : l.flags) & 1)
        s->net->up = l.flags & 1;
    return 0;
}

static int answer(struct local *s, const struct header *req, unsigned family)
{
    bool second = s->net->slot;
    bool dump = (req->flags & F_DUMP) == F_DUMP;
    if (!dump && req->type == GETLINK && second) { // by index or name, there is one
        link(req, s->port, true, s->net->up);
        return queue(s);
    }
    if (!dump || (req->type != GETLINK && req->type != GETADDR))
        return status(s, req, -EOPNOTSUPP);
    if (req->len == sizeof *req)
        return status(s, req, -EINVAL);
    // Loopback exists without a NIC, but no internet family does.
    if (req->type == GETLINK) {
        link(req, s->port, true, !second || s->net->up);
        if (net_active && !second)
            link(req, s->port, false, netif_is_up(&eth));
    } else if (second) {
        if (s->net->up && (!family || family == 2))
            address4(req, s->port, true);
    } else if (net_active) {
        if (!family || family == 2) {
            address4(req, s->port, true);
            address4(req, s->port, false);
        }
        if (net_dual && (!family || family == 10))
            addresses6(req, s->port);
    }
    int err = used ? queue(s) : 0, done = 0;
    if (err)
        return err;
    begin(req, NL_DONE, F_MULTI, s->port);
    append(&done, sizeof done);
    end();
    return queue(s);
}

long netlink_send(struct task *t, struct local *s, const char *data, size_t n)
{
    used = 0;
    for (size_t pos = 0; n - pos >= sizeof(struct header);) {
        struct header req;
        memcpy(&req, data + pos, sizeof req);
        if (req.len < sizeof req || req.len > n - pos)
            break;
        int err = 0;
        if ((req.flags & F_REQUEST) && req.type >= NEWLINK)
        {
            if (req.type == NEWLINK || req.type == SETLINK || req.type == NEWADDR) {
                err = change(t, s, &req, data + pos + sizeof req, req.len - sizeof req);
                err = err || (req.flags & F_ACK) ? status(s, &req, err) : 0;
            } else
                err = answer(s, &req, req.len > sizeof req ? (uint8_t)data[pos + sizeof req] : 0);
        }
        else if (req.flags & F_ACK)
            err = status(s, &req, 0);
        if (err) {
            used = 0;
            return err;
        }
        size_t step = ((size_t)req.len + 3) & ~3UL;
        if (step >= n - pos)
            break;
        pos += step;
    }
    return n;
}

// Only the kernel (port 0) is a valid peer. Routes have no multicast groups,
// events have two.
int netlink_peer(struct task *t, uintptr_t p, unsigned len, unsigned *port, unsigned *groups)
{
    struct nladdr a;
    if (len < sizeof a)
        return -EINVAL;
    if (copy_from_user(&t->proc->mm->space, &a, p, sizeof a))
        return -EFAULT;
    if (a.family != 16)
        return -EINVAL;
    if (a.groups && !groups)
        return -EOPNOTSUPP;
    if (groups)
        *groups = a.groups;
    if (port)
        *port = a.pid;
    return !port && a.pid ? -ECONNREFUSED : 0;
}

int netlink_option(struct task *t, struct local *s, uint64_t *a)
{
    unsigned group;
    if (!s->uevent || a[2] < 1 || a[2] > 2) // NETLINK_ADD_MEMBERSHIP and DROP
        return -ENOPROTOOPT;
    if ((int)a[4] < 4)
        return -EINVAL;
    if (copy_from_user(&t->proc->mm->space, &group, a[3], 4))
        return -EFAULT;
    if (!group || group > 32)
        return -EINVAL;
    unsigned bit = 1U << (group - 1);
    s->groups = a[2] == 1 ? s->groups | bit : s->groups & ~bit;
    return 0;
}

long netlink_call(struct task *t, struct local *s, uint64_t *a)
{
    struct name n = {0};
    unsigned port, groups = 0;
    int err;
    switch (a[8]) {
    case SYS_bind:
        if ((err = netlink_peer(t, a[1], a[2], &port, s->uevent ? &groups : NULL)))
            return err;
        if (s->port) {
            if (port && port != s->port)
                return -EINVAL;
            s->groups = groups;
            return 0;
        }
        if (port && owner(s, port))
            return -EADDRINUSE;
        s->port = port;
        s->groups = groups;
        netlink_port(t, s);
        return 0;
    case SYS_connect:
        if ((err = netlink_peer(t, a[1], a[2], NULL, NULL)))
            return err;
        netlink_port(t, s);
        return 0;
    case SYS_getsockname:
    case SYS_getpeername:
        name_addr(&n, a[8] == SYS_getsockname ? s->port : 0, a[8] == SYS_getsockname ? s->groups : 0);
        return export_name(t, &n, a[1], a[2]);
    default: // listen, accept and shutdown
        return -EOPNOTSUPP;
    }
}
