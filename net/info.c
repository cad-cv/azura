// Linux socket options, interface queries and proc network tables.
// Link state and MTU use ifreq. Address and route updates go to inet_config.
#include "internal.h"
#include <lwip/etharp.h>
#include <kernel/sysno.h>
#include <kernel/netctl.h>

// SO_BINDTODEVICE. An empty name removes the restriction.
static int bind_device(struct space *mm, struct local *s, uintptr_t p, int len)
{
    struct inet *i = s->inet;
    char name[16] = {0};
    if (len < 0)
        return -EINVAL;
    if (!i->ip)
        return -ENOTCONN;
    if (len && copy_from_user(mm, name, p, len > 15 ? 15 : len))
        return -EFAULT;
    if (s->net->slot) // only one to choose from
        return *name && !same(name, "lo") ? -ENODEV : 0;
    struct netif *n = same(name, "eth0") ? &eth : same(name, "lo") ? netif_find("lo0") : NULL;
    if (!n && *name)
        return -ENODEV;
    i->ip->netif_idx = n ? netif_get_index(n) : NETIF_NO_INDEX;
    return 0;
}
// And which one it is, nothing without a restriction. sshd asks for each login.
static int bound_device(struct space *mm, struct local *s, uintptr_t p, uintptr_t size)
{
    int len;
    if (copy_from_user(mm, &len, size, sizeof len))
        return -EFAULT;
    if (!s->inet->ip)
        return -ENOTCONN;
    uint8_t index = s->net->slot ? NETIF_NO_INDEX : s->inet->ip->netif_idx;
    const char *name = index == NETIF_NO_INDEX ? "" : index == netif_get_index(&eth) ? "eth0" : "lo";
    int need = *name ? length(name) + 1 : 0;
    if (len < need)
        return -EINVAL;
    return copy_to_user(mm, p, name, need) || copy_to_user(mm, size, &need, sizeof need) ? -EFAULT : 0;
}
int inet_option(struct task *t, struct local *s, uint64_t *a)
{
    struct space *mm = &t->proc->mm->space;
    struct inet *i = s->inet;
    int level = a[1], opt = a[2], len = a[4], val = 0;
    bool set = a[8] == SYS_setsockopt;
    if (level == 1 && opt == 25 && set)
        return bind_device(mm, s, a[3], len);
    if (level == 1 && opt == 25)
        return bound_device(mm, s, a[3], a[4]);
    if (level == 1 && (opt == 4 || opt == 7 || opt == 8 || opt == 13 || opt == 30))
        return unix_option(t, s, a);
    if (!i->ip)
        return -ENOTCONN;
    if (set) {
        if (len < 4)
            return -EINVAL;
        if (copy_from_user(mm, &val, a[3], 4))
            return -EFAULT;
    } else if (copy_from_user(mm, &len, a[4], 4))
        return -EFAULT;
    if (len < 0)
        return -EINVAL;
    if (level == 1) {
        if (opt == 15) {
            if (set)
                i->reuseport = !!val;
            val = i->reuseport;
        } else if (opt == 2 || opt == 6 || opt == 9) {
            int bit = opt == 2 ? SOF_REUSEADDR : opt == 6 ? SOF_BROADCAST : SOF_KEEPALIVE;
            if (set) {
                if (val)
                    ip_set_option(i->ip, bit);
                else
                    ip_reset_option(i->ip, bit);
            }
            val = !!ip_get_option(i->ip, bit);
        } else if (!set && opt == 39)
            val = i->v6 ? 10 : 2;
        else if (!set && opt == 3)
            val = i->ping ? DGRAM : s->type;
        else if (!set && opt == 38)
            val = s->type == STREAM ? 6 : s->type == DGRAM ? 17 : 1;
        else
            return -ENOPROTOOPT;
    } else if (level == 41 && opt == 26 && i->v6) {
        if (set) {
            if (s->bound || i->connected)
                return -EINVAL;
            i->v6only = !!val;
            if (s->type == DGRAM) {
                IP_SET_TYPE_VAL(i->udp->local_ip, val ? IPADDR_TYPE_V6 : IPADDR_TYPE_ANY);
                IP_SET_TYPE_VAL(i->udp->remote_ip, val ? IPADDR_TYPE_V6 : IPADDR_TYPE_ANY);
            }
        }
        val = i->v6only;
    } else if (level == 6 && opt >= 4 && opt <= 6 && s->type == STREAM && !s->listening) {
        // TCP_KEEPIDLE and TCP_KEEPINTVL use seconds, lwIP uses ms.
        if (set && (val < 1 || val > (opt == 6 ? 127 : 32767)))
            return -EINVAL;
        if (opt == 6) {
            if (set)
                i->tcp->keep_cnt = val;
            val = i->tcp->keep_cnt;
        } else {
            uint32_t *ms = opt == 4 ? &i->tcp->keep_idle : &i->tcp->keep_intvl;
            if (set)
                *ms = val * 1000;
            val = *ms / 1000;
        }
    } else if (level == 6 && opt == 1 && s->type == STREAM && !s->listening) {
        if (set) {
            if (val)
                tcp_nagle_disable(i->tcp);
            else
                tcp_nagle_enable(i->tcp);
        }
        val = !!tcp_nagle_disabled(i->tcp);
    } else if (!level && opt == 2) {
        if (set) {
            if (val == -1)
                val = IP_DEFAULT_TTL;
            if (val < 1 || val > 255)
                return -EINVAL;
            i->ip->ttl = val;
        }
        val = i->ip->ttl;
    } else if (!level && opt == 12 && s->type != STREAM) {
        if (set)
            i->recvttl = !!val;
        val = i->recvttl;
    } else if ((!level && opt == 11) || (level == 41 && opt == 25 && i->v6)) {
        bool *on = level ? &i->recverr6 : &i->recverr;
        if (set)
            *on = !!val;
        if (!i->recverr && !i->recverr6)
            inet_errors_drop(i);
        val = *on;
    } else if (level == 255 && opt == 1 && s->type == 3 && !i->ping) {
        if (set)
            i->filter = val;
        val = i->filter;
    } else
        return -ENOPROTOOPT;
    if (set)
        return 0;
    if (len > 4)
        len = 4;
    if (len && copy_to_user(mm, a[3], &val, len))
        return -EFAULT;
    return copy_to_user(mm, a[4], &len, 4);
}
struct ifreq {
    char name[16];
    union {
        struct ipv4 addr;
        int value;
        unsigned char data[24];
    };
};
static struct ifreq interface(bool lo)
{
    struct ifreq r = {
        .addr = {.family = 2, .ip = lo ? lwip_htonl(0x7f000001) : netif_ip4_addr(&eth)->addr}};
    memcpy(r.name, lo ? "lo" : "eth0", lo ? 3 : 5);
    return r;
}
int inet_ioctl(struct task *t, uint64_t *a)
{
    int done;
    if (net_of(t)->slot && netns_ioctl(t, a, &done))
        return done;
    struct space *mm = &t->proc->mm->space;
    if (a[1] == 0x8912) {
        struct {
            int len, pad;
            uintptr_t list;
        } conf;
        if (copy_from_user(mm, &conf, a[2], sizeof conf))
            return -EFAULT;
        struct ifreq items[] = {interface(true), interface(false)};
        unsigned size = sizeof items;
        if (conf.list) {
            if (conf.len < 0)
                return -EINVAL;
            if ((unsigned)conf.len < size)
                size = conf.len / sizeof *items * sizeof *items;
            if (copy_to_user(mm, conf.list, items, size))
                return -EFAULT;
        }
        return copy_to_user(mm, a[2], &size, 4);
    }
    struct ifreq r;
    if (copy_from_user(mm, &r, a[2], sizeof r))
        return -EFAULT;
    r.name[15] = 0;
    bool lo = same(r.name, "lo");
    if (a[1] == 0x8910) {
        if (r.value != 1 && r.value != 2)
            return -ENODEV;
        lo = r.value == 1;
    } else if (!lo && !same(r.name, "eth0"))
        return -ENODEV;
    if ((a[1] == NET_ADDRESS || a[1] == NET_GATEWAY || a[1] == 0x8914 || a[1] == 0x8922) &&
        !capable(t, CAP_NET_ADMIN))
        return -EPERM;
    if (a[1] == NET_ADDRESS || a[1] == NET_GATEWAY)
        return lo ? -EOPNOTSUPP : inet_config(a[1], &r);
    if (a[1] == 0x8914) {
        if (lo)
            return -EOPNOTSUPP;
        if (r.value & 1)
            netif_set_up(&eth);
        else
            netif_set_down(&eth);
        net_pending = true;
        return 0;
    }
    if (a[1] == 0x8922) {
        if (lo || r.value < 1280 || r.value > 1500)
            return -EINVAL;
        eth.mtu = r.value;
        eth.mtu6 = r.value;
        return 0;
    }
    r = interface(lo);
    switch (a[1]) {
    case 0x8910:
    case 0x8915:
    case 0x8917:
        break;
    case 0x8913:
        r.value = lo ? 0x49 : netif_is_up(&eth) ? 0x1043 : 0x1002;
        break;
    case 0x8919:
        r.addr.ip = lo ? 0 : netif_ip4_addr(&eth)->addr | ~netif_ip4_netmask(&eth)->addr;
        break;
    case 0x891b:
        r.addr.ip = lo ? 255 : netif_ip4_netmask(&eth)->addr;
        break;
    case 0x891d:
        r.value = 0;
        break;
    case 0x8921:
        r.value = lo ? 65536 : eth.mtu;
        break;
    case 0x8927:
        memset(r.data, 0, sizeof r.data);
        r.addr.family = lo ? 772 : 1;
        if (!lo)
            memcpy(r.data + 2, eth.hwaddr, 6);
        break;
    case 0x8933:
        r.value = lo ? 1 : 2;
        break;
    case 0x8942:
        r.value = 128;
        break;
    default:
        return -ENOTTY;
    }
    return copy_to_user(mm, a[2], &r, sizeof r);
}
void inet_proc(struct task *t, const char *name)
{
    struct netns *net = t ? net_of(t) : &init_netns;
    if (net->slot && !same(name, "resolv.conf") && netns_proc(net, name))
        return;
    if (same(name, "resolv.conf"))
        inet_resolver();
    else if (same(name, "if_inet6"))
        inet_addresses6();
    else if (same(name, "dev")) {
        emit("Inter-|   Receive                                                |  Transmit\n face "
             "|bytes packets errs drop fifo frame compressed multicast|bytes packets errs drop "
             "fifo colls carrier compressed\n");
        if (net_active) {
            emit("    lo: 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n");
            emit("  eth0: %l %l 0 0 0 0 0 0 %l %l 0 %l 0 0 0 0\n", rx_bytes, rx_packets, tx_bytes,
                 tx_packets, tx_drops);
        }
    } else if (same(name, "route")) {
        emit("Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\tMTU\tWindow\tIRTT\n");
        if (net_active) {
            if (netif_ip4_gw(&eth)->addr)
                emit("eth0\t00000000\t%08x\t0003\t0\t0\t0\t00000000\t0\t0\t0\n",
                     (uint64_t)netif_ip4_gw(&eth)->addr);
            if (netif_ip4_addr(&eth)->addr)
                emit("eth0\t%08x\t00000000\t0001\t0\t0\t0\t%08x\t0\t0\t0\n",
                     (uint64_t)(netif_ip4_addr(&eth)->addr & netif_ip4_netmask(&eth)->addr),
                     (uint64_t)netif_ip4_netmask(&eth)->addr);
        }
    } else if (same(name, "arp")) {
        emit("IP address       HW type Flags HW address Mask Device\n");
        struct eth_addr *mac;
        ip4_addr_t *ip;
        struct netif *n;
        for (unsigned j = 0; j < ARP_TABLE_SIZE; j++)
            if (etharp_get_entry(j, &ip, &n, &mac)) {
                emit("%s 0x1 0x2 ", ip4addr_ntoa(ip));
                for (unsigned k = 0; k < 6; k++)
                    emit("%s%02x", k ? ":" : "", (uint64_t)mac->addr[k]);
                emit(" * eth0\n");
            }
    } else {
        emit("  sl  local_address rem_address st tx_queue rx_queue tr tm->when retrnsmt uid "
             "timeout inode\n");
        bool v6 = same(name, "tcp6") || same(name, "udp6") || same(name, "raw6");
        unsigned type = same(name, "tcp") || same(name, "tcp6")   ? STREAM
                        : same(name, "udp") || same(name, "udp6") ? DGRAM
                                                                  : 3,
                 idx = 0;
        for (struct local *s = locals; s; s = s->next)
            if (s->net == net && s->inet && s->inet->v6 == v6 && s->type == type && s->bound &&
                !s->inet->ping) {
                emit(" %u:", idx++);
                for (int j = 0; j < 2; j++) {
                    const void *a = j ? (void *)&s->peer.addr : (void *)&s->name.addr;
                    emit(" ");
                    if (v6) {
                        struct ipv6 addr;
                        memcpy(&addr, a, sizeof addr);
                        for (int k = 0; k < 4; k++)
                            emit("%08x", (uint64_t)addr.ip[k]);
                        emit(":%04x", (uint64_t)lwip_ntohs(addr.port));
                    } else {
                        struct ipv4 addr;
                        memcpy(&addr, a, sizeof addr);
                        emit("%08x:%04x", (uint64_t)addr.ip, (uint64_t)lwip_ntohs(addr.port));
                    }
                }
                uint64_t state = s->listening          ? 10
                                 : s->inet->connecting ? 2
                                 : s->inet->eof        ? 8
                                 : s->inet->connected  ? 1
                                                       : 7;
                emit(" %02x 00000000:%08x 00:00000000 00000000 0 0 %u\n", state, (uint64_t)s->used,
                     s->ino);
            }
    }
}
