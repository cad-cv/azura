// EL1 network task. Run bounded RX batches, deferred loopback and timers. No
// device means no worker.
#include "internal.h"
#include <lwip/init.h>
#include <lwip/mem.h>
#include <lwip/timeouts.h>
#include <lwip/dhcp.h>
#include <lwip/dns.h>
#include <lwip/etharp.h>
#include <lwip/ethip6.h>
#include <netif/ethernet.h>
#include <arch/cpu.h>
struct netif eth;
bool net_active, net_pending, net_dual;
static uint32_t fallback;
static bool configured, guessed; // guessed: the address is that of QEMU, a lease may still come
void inet_manual(void)
{
    guessed = false;
    configured = true;
    dhcp_stop(&eth);
}
static unsigned char mac[6];

uint32_t sys_now(void) { return monotonic_ns() / 1000000; }
// Ports, sequence numbers and query IDs, which nobody may guess. The clock is
// only for machines without any source.
uint32_t net_random(void)
{
    static uint32_t x;
    uint32_t good;
    if (random_word(&good))
        return good;
    x ^= monotonic_ns();
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return x;
}
static err_t output(struct netif *n, struct pbuf *p)
{
    (void)n;
    return net_send(p) ? ERR_OK : ERR_MEM;
}
static err_t setup(struct netif *n)
{
    n->name[0] = 'e';
    n->name[1] = 'n';
    n->hwaddr_len = 6;
    memcpy(n->hwaddr, mac, 6);
    n->mtu = 1500;
    n->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_LINK_UP;
    n->output = etharp_output;
    n->output_ip6 = ethip6_output;
    if (net_dual)
        n->flags |= NETIF_FLAG_MLD6;
    n->linkoutput = output;
    return ERR_OK;
}
struct received {
    struct pbuf_custom c;
    void *data;
};
static void recycle(struct pbuf *p)
{
    net_recycle(((struct received *)p)->data);
    mem_free(p);
}
void net_input(void *data, unsigned size, bool lent)
{
    struct pbuf *p = NULL;
    if (lent) {
        struct received *r = mem_malloc(sizeof *r);
        if (!r) {
            net_recycle(data);
            return;
        }
        r->c.custom_free_function = recycle;
        r->data = data;
        p = pbuf_alloced_custom(PBUF_RAW, size, PBUF_REF, &r->c, data, size);
    } else {
        p = pbuf_alloc(PBUF_RAW, size, PBUF_POOL);
        if (!p)
            return;
        pbuf_take(p, data, size);
    }
    if (eth.input(p, &eth) != ERR_OK)
        pbuf_free(p);
}
// A lease takes some milliseconds. Programs should not start without a route
// because of that, so poll for it, but not for long if nobody answers.
static void settle(void)
{
    for (uint32_t start = sys_now(); !dhcp_supplied_address(&eth) && sys_now() - start < 100;) {
        net_drain();
        sys_check_timeouts();
        cpu_relax();
    }
}
void net_init(void)
{
    if (!net_probe(mac))
        return;
    lwip_init();
    NETIF_SET_CHECKSUM_CTRL(netif_find("lo0"), NETIF_CHECKSUM_GEN_IP | NETIF_CHECKSUM_GEN_ICMP |
                                                    NETIF_CHECKSUM_GEN_ICMP6);
    inet_errors_init();
    if (!netif_add(&eth, NULL, NULL, NULL, NULL, setup, ethernet_input))
        return;
    netif_set_default(&eth);
    if (net_dual) {
        netif_create_ip6_linklocal_address(&eth, 1);
        netif_set_ip6_autoconfig_enabled(&eth, 1);
    }
    netif_set_up(&eth);
    fallback = sys_now() + 4000;
    dhcp_start(&eth);
    settle();
    net_active = net_pending = true;
}
// newc installs the QEMU resolver on both roots. Keep the worker free of
// disk waits. On tmpfs a non-default lease can replace the boot template.
static void resolver(const char *dns)
{
    if (same(dns, "10.0.2.3") || same(dns, "0.0.0.0") || vfs_root->node->ext)
        return;
    struct dentry *d = vfs_root;
    const char *path[] = {"etc", "resolv.conf"};
    for (unsigned j = 0; j < 2; j++) {
        for (d = d->children; d && !same(d->name, path[j]); d = d->next) {
        }
        if (!d)
            return;
    }
    if (TYPE(d) != REG)
        return;
    char line[64] = "nameserver ";
    const char rest[] = "\noptions attempts:1 timeout:1\n";
    size_t len = length(dns);
    memcpy(line + 11, dns, len);
    memcpy(line + 11 + len, rest, sizeof rest);
    size_t total = length(line);
    if (!resize(d->node, total))
        inode_copy(d->node, 0, line, total, true);
}
static void network_task(void)
{
    net_pending = false;
    net_drain();
    netif_poll_all();
    sys_check_timeouts();
    inet_tick();
    if (!configured || (guessed && dhcp_supplied_address(&eth))) {
        bool lease = dhcp_supplied_address(&eth);
        if (!lease && (int32_t)(sys_now() - fallback) >= 0) {
            guessed = true;
            ip4_addr_t ip, mask, gw;
            ip_addr_t dns;
            IP4_ADDR(&ip, 10, 0, 2, 15);
            IP4_ADDR(&mask, 255, 255, 255, 0);
            IP4_ADDR(&gw, 10, 0, 2, 2);
            IP_ADDR4(&dns, 10, 0, 2, 3);
            netif_set_addr(&eth, &ip, &mask, &gw);
            dns_setserver(0, &dns);
        }
        if (!ip_addr_isany_val(eth.ip_addr)) {
            char ip[16], gw[16], dns[16];
            ipaddr_ntoa_r(&eth.ip_addr, ip, 16);
            ipaddr_ntoa_r(&eth.gw, gw, 16);
            ipaddr_ntoa_r(dns_getserver(0), dns, 16);
            klog(KERN_INFO, "eth0 %s ip=%s gw=%s dns=%s", lease ? "DHCP" : "static", ip, gw, dns);
            resolver(dns);
            configured = true;
            guessed = !lease;
        }
    }
    scheduler_trap();
    __builtin_unreachable();
}
unsigned net_rest(void)
{
    uint32_t rest = net_active ? sys_timeouts_sleeptime() : UINT32_MAX;
    return inet_short && rest > 10 ? 10 : rest; // a writer tries again soon
}
struct frame *net_schedule(void)
{
    static _Alignas(16) char stack[32768];
    struct frame *f = (struct frame *)(stack + sizeof stack) - 1;
    *f = (struct frame){0};
    frame_enter_kernel(f, network_task, f, false);
    return f;
}
