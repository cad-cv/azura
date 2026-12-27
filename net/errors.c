// ICMP errors for UDP, ping and raw sockets. errors_init registers one raw PCB
// per family, inet_report queues for IP_RECVERR and inet_errqueue serves
// MSG_ERRQUEUE. TCP accepts the option, but lwIP drops ICMP errors for it.
#include "internal.h"
#include <lwip/ip.h>

#define QUOTE 1280
#define ENTRIES 64
struct extended {
    uint32_t error;
    unsigned char origin, type, code, pad;
    uint32_t info, data;
};
struct icmp_error {
    bool v6, hard;
    struct extended e;
    unsigned proto, local, remote; // ports, or the echo identifier in local
    ip_addr_t from, to;            // of the packet that failed
    const unsigned char *payload;
    unsigned size;
};

// Negative values end up in sk_err without IP_RECVERR as well.
static int convert(bool v6, unsigned type, unsigned code)
{
    static const short unreachable[] = {ENETUNREACH,  EHOSTUNREACH,  -ENOPROTOOPT,  -ECONNREFUSED,
                                        EMSGSIZE,     EOPNOTSUPP,    -ENETUNREACH,  -EHOSTDOWN,
                                        -ENONET,      -ENETUNREACH,  -EHOSTUNREACH, ENETUNREACH,
                                        EHOSTUNREACH, -EHOSTUNREACH, -EHOSTUNREACH, -EHOSTUNREACH};
    static const short unreachable6[] = {ENETUNREACH,   -EACCES, EHOSTUNREACH, EHOSTUNREACH,
                                         -ECONNREFUSED, -EACCES, -EACCES};
    if (v6)
        return type == 1 && code < 7 ? unreachable6[code]
               : type == 2           ? EMSGSIZE
               : type == 3           ? EHOSTUNREACH
               : type == 4           ? -EPROTO
                                     : 0;
    return type == 3 && code < 16 ? unreachable[code] : type == 11 ? EHOSTUNREACH : type == 12 ? -EPROTO : 0;
}
static bool matches(struct local *s, struct icmp_error *x)
{
    struct inet *i = s->inet;
    if (!i || !i->ip || s->type == STREAM)
        return false;
    if (i->connected && !ip_addr_eq(&i->ip->remote_ip, &x->to))
        return false;
    if (s->type == DGRAM)
        return x->proto == IP_PROTO_UDP && i->udp->local_port == x->local &&
               (!i->connected || i->udp->remote_port == x->remote) &&
               (ip_addr_isany_val(i->ip->local_ip) || ip_addr_eq(&i->ip->local_ip, &x->from));
    return x->proto == IP_PROTO_ICMP && (!i->ping || i->ident == x->local);
}
static void inet_report(struct local *s, struct icmp_error *x, const ip_addr_t *offender)
{
    struct inet *i = s->inet;
    if (x->v6 ? i->recverr6 : i->recverr) {
        struct message **end = &i->errors;
        unsigned n = 0;
        for (; *end; end = &(*end)->next)
            n++;
        struct name name;
        inet_name(s, &name, offender, 0);
        unsigned size = sizeof x->e + name.len;
        struct message *m = n < ENTRIES ? kmalloc(sizeof *m + size + x->size) : NULL;
        if (!m)
            return;
        *m = (struct message){.refs = 1, .size = size + x->size, .offset = size, .report = size};
        memcpy(m->data, &x->e, sizeof x->e);
        memcpy(m->data + sizeof x->e, &name.addr, name.len);
        memcpy(m->data + size, x->payload, x->size);
        inet_name(s, &m->name, &x->to, x->remote);
        *end = m;
    } else if (!x->hard || !i->connected)
        return;
    s->error = x->e.error;
    unix_edge(s, POLL_ALL);
}
static u8_t failure(void *arg, struct raw_pcb *pcb, struct pbuf *p, const ip_addr_t *offender)
{
    static unsigned char b[QUOTE];
    (void)pcb;
    struct icmp_error x = {.v6 = arg != NULL};
    unsigned n = pbuf_copy_partial(p, b, sizeof b, ip_current_header_tot_len());
    if (n < 8)
        return 0;
    int error = convert(x.v6, b[0], b[1]);
    if (!error)
        return 0;
    x.hard = error < 0;
    x.e = (struct extended){.error = error < 0 ? -error : error, .origin = x.v6 ? 3 : 2, .type = b[0], .code = b[1]};
    if (error == 90)
        x.e.info = x.v6 ? b[4] << 24 | b[5] << 16 | b[6] << 8 | b[7] : b[6] << 8 | b[7];
    const unsigned char *h = b + 8;
    unsigned size = x.v6 ? 40 : (h[0] & 15) * 4;
    if (size < 20 || n < 8 + size + 8 || h[0] >> 4 != (x.v6 ? 6 : 4))
        return 0;
    if (x.v6) {
        ip_addr_set_any(true, &x.from);
        ip_addr_set_any(true, &x.to);
        memcpy(ip_2_ip6(&x.from)->addr, h + 8, 16);
        memcpy(ip_2_ip6(&x.to)->addr, h + 24, 16);
        ip6_addr_assign_zone(ip_2_ip6(&x.from), IP6_UNICAST, ip_current_input_netif());
        ip6_addr_assign_zone(ip_2_ip6(&x.to), IP6_UNICAST, ip_current_input_netif());
        x.proto = h[6];
    } else {
        ip_addr_set_any(false, &x.from);
        ip_addr_set_any(false, &x.to);
        memcpy(&ip_2_ip4(&x.from)->addr, h + 12, 4);
        memcpy(&ip_2_ip4(&x.to)->addr, h + 16, 4);
        x.proto = h[9];
        if ((h[6] & 0x1f) | h[7])
            return 0; // a later fragment quotes no ports
    }
    h += size;
    if (x.proto == IP_PROTO_UDP) {
        x.local = h[0] << 8 | h[1];
        x.remote = h[2] << 8 | h[3];
        x.payload = h + 8;
    } else {
        x.local = h[4] << 8 | h[5];
        x.payload = h;
    }
    x.size = b + n - x.payload;
    for (struct local *s = locals; s; s = s->next)
        if (matches(s, &x))
            inet_report(s, &x, offender);
    return 0; // others still want the packet
}
void inet_errors_init(void)
{
    struct raw_pcb *v4 = raw_new(IP_PROTO_ICMP), *v6 = raw_new_ip_type(IPADDR_TYPE_V6, IP6_NEXTH_ICMP6);
    raw_recv(v4, failure, NULL);
    raw_recv(v6, failure, v6);
}
void inet_errors_drop(struct inet *i)
{
    while (i->errors) {
        struct message *m = i->errors;
        i->errors = m->next;
        message_put(m);
    }
}
// The caller owns the entry. SO_ERROR moves on to the next one, as on Linux.
struct message *inet_errqueue(struct local *s)
{
    struct message *m = s->inet->errors;
    if (m) {
        s->inet->errors = m->next;
        s->error = m->next ? ((struct extended *)m->next->data)->error : 0;
    }
    return m;
}
