// Network namespaces with a loopback of their own. The nth one owns
// 127.(63+n).0.1 on a separate lwIP interface, sockets inside see 127.0.0.1.
// netns_input keeps its packets away from the wildcard sockets of others.
#include "internal.h"
#include <lwip/priv/tcp_priv.h>

#define SLOTS 65 // slot 0 is the first namespace, with eth0
struct netns init_netns = {.ns = {1, NS_NET, 0xeffffff9, &init_userns, NULL}, .up = true};
static struct netns *spaces[SLOTS];
static struct netif loops[SLOTS]; // added once and used again
static bool added[SLOTS];
static unsigned count;

bool netns_address(uint32_t ip)
{
    ip = lwip_ntohl(ip);
    unsigned slot = (ip >> 16 & 255) - 63;
    return count && ip >> 24 == 127 && slot - 1 < SLOTS - 1 && added[slot];
}

uint32_t netns_inner(struct netns *n, uint32_t ip)
{
    return (ip & lwip_htonl(0xff00ffff)) | lwip_htonl((63 + n->slot) << 16);
}

static err_t loop_output(struct netif *n, struct pbuf *p, const ip4_addr_t *to)
{
    (void)to;
    return netif_loop_output(n, p);
}

static err_t loop_setup(struct netif *n)
{
    n->name[0] = 'l';
    n->name[1] = 'n';
    n->output = loop_output;
    NETIF_SET_CHECKSUM_CTRL(n, NETIF_CHECKSUM_DISABLE_ALL);
    return ERR_OK;
}

static bool loop_add(unsigned slot)
{
    if (added[slot] || !net_active)
        return true;
    struct netif *n = &loops[slot];
    ip4_addr_t ip, mask, none = {0};
    ip.addr = lwip_htonl(0x7f000001 | (63 + slot) << 16);
    mask.addr = lwip_htonl(0xffff0000);
    if (!netif_add(n, &ip, &mask, &none, NULL, loop_setup, ip_input))
        return false;
    netif_set_link_up(n);
    netif_set_up(n);
    return added[slot] = true;
}

struct ns *netns_new(struct userns *owner)
{
    unsigned slot = 1;
    while (slot < SLOTS && spaces[slot])
        slot++;
    struct netns *n = slot < SLOTS && loop_add(slot) ? kmalloc(sizeof *n) : NULL;
    if (!n)
        return NULL;
    *n = (struct netns){.slot = slot};
    ns_new(&n->ns, NS_NET, owner);
    spaces[slot] = n;
    count++;
    return &n->ns;
}

void netns_free(struct ns *ns)
{
    spaces[((struct netns *)ns)->slot] = NULL;
    count--;
}

// lwIP refuses a port that anybody has on the wildcard address. While s binds,
// sockets of other namespaces look as if they permitted that.
void netns_share(struct local *s, bool begin)
{
    static bool own;
    if (!count)
        return;
    for (struct local *p = locals; p; p = p->next) {
        if (!p->inet || !p->inet->ip || p->type == 3 || p->net == s->net)
            continue;
        if (begin && (p->inet->lent = !ip_get_option(p->inet->ip, SOF_REUSEADDR)))
            ip_set_option(p->inet->ip, SOF_REUSEADDR);
        else if (!begin && p->inet->lent)
            ip_reset_option(p->inet->ip, SOF_REUSEADDR);
    }
    if (begin && (own = !ip_get_option(s->inet->ip, SOF_REUSEADDR)))
        ip_set_option(s->inet->ip, SOF_REUSEADDR);
    else if (!begin && own)
        ip_reset_option(s->inet->ip, SOF_REUSEADDR);
}

// Whether a packet has a receiver in its namespace. lwIP would otherwise give
// it to a socket of the first one that is bound to every address.
static bool expected(struct netns *net, unsigned type, unsigned port)
{
    for (struct local *s = locals; s; s = s->next)
        if (s->net == net && s->inet && s->inet->ip && s->type == type &&
            (type == STREAM ? s->inet->tcp->local_port : s->inet->udp->local_port) == port)
            return true;
    return false;
}

int netns_input(struct pbuf *p, struct netif *in)
{
    if (in->name[1] != 'n' || in->name[0] != 'l' || p->len < IP_HLEN)
        return 0;
    const struct ip_hdr *h = p->payload;
    unsigned head = IPH_HL_BYTES(h), protocol = IPH_PROTO(h);
    struct netns *net = spaces[(lwip_ntohl(h->dest.addr) >> 16 & 255) - 63];
    bool drop = !net;
    if (net && (IPH_OFFSET(h) & PP_HTONS(IP_OFFMASK)) == 0) {
        if (protocol == IP_PROTO_UDP && p->tot_len >= head + 8)
            drop = !expected(net, DGRAM, pbuf_get_at(p, head + 2) << 8 | pbuf_get_at(p, head + 3));
        struct tcp_hdr t;
        // Only a first SYN looks for a listener.
        if (protocol == IP_PROTO_TCP && pbuf_copy_partial(p, &t, sizeof t, head) == sizeof t &&
            (TCPH_FLAGS(&t) & (TCP_SYN | TCP_ACK | TCP_RST)) == TCP_SYN &&
            !expected(net, STREAM, lwip_ntohs(t.dest))) {
            ip_addr_t from, to;
            ip_addr_copy_from_ip4(from, h->src);
            ip_addr_copy_from_ip4(to, h->dest);
            tcp_rst(NULL, 0, lwip_ntohl(t.seqno) + 1, &to, &from, lwip_ntohs(t.dest), lwip_ntohs(t.src));
            drop = true;
        }
    }
    if (drop)
        pbuf_free(p);
    return drop;
}

// Interface requests for the only interface. False leaves the call to others.
bool netns_ioctl(struct task *t, uint64_t *a, int *result)
{
    struct space *mm = &t->proc->mm->space;
    struct netns *net = net_of(t);
    struct { char name[16]; union { struct ipv4 addr; int value; short flags; char data[24]; }; } r;
    if (a[1] == 0x8912) { // SIOCGIFCONF
        struct { int len, pad; uintptr_t list; } conf;
        *result = -EFAULT;
        if (copy_from_user(mm, &conf, a[2], sizeof conf))
            return true;
        memset(&r, 0, sizeof r);
        memcpy(r.name, "lo", 3);
        r.addr = (struct ipv4){.family = 2, .ip = lwip_htonl(0x7f000001)};
        int size = !net->up || (conf.list && conf.len < (int)sizeof r) ? 0 : (int)sizeof r;
        if (!size || !conf.list || !copy_to_user(mm, conf.list, &r, size))
            *result = copy_to_user(mm, a[2], &size, sizeof size) ? -EFAULT : 0;
        return true;
    }
    *result = -EFAULT;
    if (copy_from_user(mm, &r, a[2], sizeof r))
        return true;
    r.name[15] = 0;
    *result = -ENODEV;
    if (a[1] == 0x8910 ? r.value != 1 : !same(r.name, "lo"))
        return true;
    if (a[1] == 0x8914 || a[1] == 0x8916 || a[1] == 0x891c) { // flags, address and netmask
        *result = net_capable(t, CAP_NET_ADMIN) ? 0 : -EPERM;
        if (!*result && a[1] == 0x8914)
            net->up = r.flags & 1;
        return true;
    }
    if (a[1] == 0x8913) {
        r.value = net->up ? 0x49 : 8;
        *result = copy_to_user(mm, a[2], &r, sizeof r) ? -EFAULT : 0;
        return true;
    }
    return false;
}

bool netns_proc(struct netns *net, const char *name)
{
    (void)net;
    if (same(name, "dev"))
        emit("Inter-|   Receive                                                |  Transmit\n face "
             "|bytes packets errs drop fifo frame compressed multicast|bytes packets errs drop "
             "fifo colls carrier compressed\n    lo: 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n");
    else if (same(name, "route"))
        emit("Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\tMTU\tWindow\tIRTT\n");
    else if (same(name, "arp"))
        emit("IP address       HW type Flags HW address Mask Device\n");
    else
        return same(name, "if_inet6");
    return true;
}
