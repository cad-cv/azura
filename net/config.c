// eth0 configuration and proc views. Manual IPv4 assignment takes
// ownership from DHCP without blocking the network worker on storage.
#include "internal.h"
#include <kernel/netctl.h>
#include <lwip/dhcp.h>
#include <lwip/dns.h>

static int address6(struct net_config *req)
{
    if (!net_dual)
        return -EAFNOSUPPORT;
    if (req->prefix != 64)
        return -EINVAL;
    ip6_addr_t addr = {0};
    memcpy(addr.addr, req->bytes, 16);
    if (ip6_addr_isany(&addr) || ip6_addr_isloopback(&addr) || ip6_addr_ismulticast(&addr) ||
        ip6_addr_islinklocal(&addr))
        return -EINVAL;
    int idx = netif_get_ip6_addr_match(&eth, &addr);
    if (req->action == NET_DELETE) {
        if (idx < 0)
            return -EADDRNOTAVAIL;
        netif_ip6_addr_set_state(&eth, idx, IP6_ADDR_INVALID);
        return 0;
    }
    if (idx >= 0)
        return req->action == NET_ADD ? -EEXIST : 0;
    return netif_add_ip6_address(&eth, &addr, NULL) == ERR_OK ? 0 : -ENOBUFS;
}
int inet_config(unsigned op, const void *request)
{
    struct net_config req;
    memcpy(&req, request, sizeof req);
    if (req.action > NET_DELETE)
        return -EINVAL;
    if (req.family == 10 && op == NET_ADDRESS)
        return address6(&req);
    if (req.family != 2 || req.prefix > 32)
        return -EINVAL;
    ip4_addr_t next, ip = *netif_ip4_addr(&eth), mask = *netif_ip4_netmask(&eth),
                     gw = *netif_ip4_gw(&eth);
    memcpy(&next.addr, req.bytes, 4);
    if (req.action != NET_DELETE && (!next.addr || ip4_addr_isloopback(&next) ||
                                     ip4_addr_ismulticast(&next) || next.addr == 0xffffffff))
        return -EINVAL;
    if (op == NET_GATEWAY) {
        if (req.action == NET_ADD && gw.addr)
            return -EEXIST;
        if (req.action == NET_DELETE && !gw.addr)
            return -ESRCH;
        if (req.action != NET_DELETE && (!ip.addr || !ip4_addr_net_eq(&next, &ip, &mask)))
            return -ENETUNREACH;
        gw.addr = req.action == NET_DELETE ? 0 : next.addr;
        netif_set_gw(&eth, &gw);
    } else {
        if (req.action == NET_ADD && ip.addr)
            return -EEXIST;
        unsigned prefix = req.prefix;
        uint32_t newmask = prefix ? lwip_htonl(0xffffffffu << (32 - prefix)) : 0;
        if (req.action == NET_DELETE) {
            if (!ip.addr || ip.addr != next.addr || mask.addr != newmask)
                return -EADDRNOTAVAIL;
            ip.addr = mask.addr = gw.addr = 0;
        } else {
            ip = next;
            mask.addr = newmask;
            if (!ip4_addr_net_eq(&gw, &ip, &mask))
                gw.addr = 0;
        }
        inet_manual();
        netif_set_addr(&eth, &ip, &mask, &gw);
    }
    net_pending = true;
    return 0;
}

void inet_resolver(void)
{
    const ip_addr_t *server = net_active ? dns_getserver(0) : NULL;
    emit("nameserver %s\noptions attempts:1 timeout:1\n",
         server && !ip_addr_isany(server) ? ipaddr_ntoa(server) : "10.0.2.3");
}
void inet_addresses6(void)
{
    if (!net_active || !net_dual)
        return;
    emit("00000000000000000000000000000001 01 80 10 80 lo\n");
    for (int j = 0; j < LWIP_IPV6_NUM_ADDRESSES; j++) {
        u8_t state = netif_ip6_addr_state(&eth, j);
        if (ip6_addr_isinvalid(state))
            continue;
        const ip6_addr_t *a = netif_ip6_addr(&eth, j);
        for (int k = 0; k < 4; k++)
            emit("%08x", (uint64_t)lwip_ntohl(a->addr[k]));
        emit(" 02 40 %s %s eth0\n", ip6_addr_islinklocal(a) ? "20" : "00",
             ip6_addr_isvalid(state) ? "80" : "40");
    }
}
