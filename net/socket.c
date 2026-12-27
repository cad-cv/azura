// Dual-stack socket syscalls. Blocking operations sleep on their socket and retry.
// No user pointer or PCB reference survives a scheduler switch.
#include <kernel/sysno.h>
#include "internal.h"

static int address(struct task *t, struct inet *i, uintptr_t p, unsigned len, ip_addr_t *ip,
                   unsigned *port)
{
    union {
        struct ipv4 v4;
        struct ipv6 v6;
    } a = {0};
    unsigned size = i->v6 ? sizeof a.v6 : sizeof a.v4;
    if (len < size)
        return -EINVAL;
    if (stable_from_user(t, &a, p, size))
        return -EFAULT;
    if (a.v4.family != (i->v6 ? 10 : 2))
        return -EAFNOSUPPORT;
    *port = lwip_ntohs(a.v4.port);
    ip_addr_set_any(i->v6, ip);
    if (i->v6) {
        if (a.v6.scope && a.v6.scope != 2)
            return -ENODEV;
        memcpy(ip_2_ip6(ip)->addr, a.v6.ip, 16);
        if (ip6_addr_isipv4mappedipv6(ip_2_ip6(ip))) {
            if (i->v6only)
                return -ENETUNREACH;
            ip_addr_set_ip4_u32_val(*ip, a.v6.ip[3]);
        } else if (ip6_addr_islinklocal(ip_2_ip6(ip)))
            ip6_addr_assign_zone(ip_2_ip6(ip), IP6_UNICAST, &eth);
    } else
        ip_2_ip4(ip)->addr = a.v4.ip;
    return 0;
}
// Inside another namespace 127.0.0.1 is the address of its own interface. The
// first one cannot name those.
static int confine(struct local *s, ip_addr_t *ip, bool any)
{
    if (!s->net->slot)
        return IP_IS_V4(ip) && netns_address(ip_2_ip4(ip)->addr) ? -ENETUNREACH : 0;
    uint32_t *a = &ip_2_ip4(ip)->addr;
    if (any && !*a)
        *a = lwip_htonl(0x7f000001);
    if (!s->net->up || (lwip_ntohl(*a) >> 24) != 127)
        return any && (lwip_ntohl(*a) >> 24) != 127 ? -EADDRNOTAVAIL : any ? 0 : -ENETUNREACH;
    *a = netns_inner(s->net, *a);
    return 0;
}
static int result(err_t err)
{
    switch (err) {
    case ERR_OK:
        return 0;
    case ERR_USE:
        return -EADDRINUSE;
    case ERR_RTE:
        return -ENETUNREACH;
    case ERR_MEM:
    case ERR_BUF:
        return -ENOBUFS;
    case ERR_RST:
        return -ECONNRESET;
    case ERR_CONN:
        return -ENOTCONN;
    default:
        return -EINVAL;
    }
}
static void update(struct local *s)
{
    struct inet *i = s->inet;
    unsigned port = s->type == STREAM  ? i->tcp->local_port
                    : s->type == DGRAM ? i->udp->local_port
                                       : i->ident;
    ip_addr_t ip = i->ip->local_ip;
    if (ip_addr_isany_val(ip) && s->type != STREAM && i->connected) {
        const ip_addr_t *remote = &i->ip->remote_ip;
        if (ip_addr_isloopback(remote))
            ip_addr_set_loopback_val(IP_IS_V6(remote), ip);
        else if (IP_IS_V6(remote)) {
            const ip_addr_t *src = ip6_select_source_address(&eth, ip_2_ip6(remote));
            if (src)
                ip = *src;
        } else
            ip = eth.ip_addr;
    }
    inet_name(s, &s->name, &ip, port);
    s->bound = true;
}
static int bind_socket(struct local *s, ip_addr_t ip, unsigned port)
{
    struct inet *i = s->inet;
    if (s->bound || !i->ip)
        return -EINVAL;
    if (!s->net->slot && !ip_addr_isany_val(ip) && !ip_addr_isloopback(&ip) &&
        (IP_IS_V6(&ip) ? netif_get_ip6_addr_match(&eth, ip_2_ip6(&ip)) < 0
                       : !ip_addr_eq(&ip, &eth.ip_addr)))
        return -EADDRNOTAVAIL;
    if (i->v6 && !i->v6only && IP_IS_V6(&ip) && ip_addr_isany_val(ip))
        ip = *IP_ANY_TYPE;
    int busy = confine(s, &ip, true);
    if (busy)
        return busy;
    busy = inet_ident(s, port);
    if (busy)
        return busy;
    netns_share(s, true);
    err_t r = s->type == STREAM  ? tcp_bind(i->tcp, &ip, port)
              : s->type == DGRAM ? udp_bind(i->udp, &ip, port)
                                 : raw_bind(i->raw, &ip);
    netns_share(s, false);
    if (!r)
        update(s);
    return result(r);
}
static int listen_socket(struct local *s, unsigned backlog)
{
    struct inet *i = s->inet;
    if (s->type != STREAM)
        return -EOPNOTSUPP;
    if (!i->tcp || i->connecting || i->connected)
        return -EINVAL;
    if (!s->bound) {
        ip_addr_t any;
        ip_addr_set_any_val(i->v6, any);
        int r = bind_socket(s, any, 0);
        if (r)
            return r;
    }
    if (!s->listening) {
        err_t err;
        struct tcp_pcb *pcb = tcp_listen_with_backlog_and_err(i->tcp, 255, &err);
        if (!pcb)
            return result(err);
        i->tcp = pcb;
        tcp_arg(pcb, s);
        tcp_accept(pcb, inet_accept);
        s->listening = true;
    }
    s->backlog = backlog > 4096 ? 4096 : backlog ? backlog : 1;
    return 0;
}
static int connect_socket(struct task *t, struct local *s, ip_addr_t ip, unsigned port)
{
    struct inet *i = s->inet;
    if (ip_addr_isany_val(ip))
        ip_addr_set_loopback_val(i->v6, ip);
    if (s->listening)
        return -EISCONN;
    int far = confine(s, &ip, false);
    if (far)
        return far;
    if (s->type != STREAM) {
        inet_ident(s, 0);
        err_t r = s->type == DGRAM ? udp_connect(i->udp, &ip, port) : raw_connect(i->raw, &ip);
        if (!r) {
            i->connected = true;
            update(s);
            inet_name(s, &s->peer, &ip, port);
        }
        return result(r);
    }
    if (s->error) {
        int e = s->error;
        s->error = 0;
        return -e;
    }
    if (i->connected)
        return t->deadline ? 0 : -EISCONN;
    if (!i->tcp)
        return -ECONNABORTED;
    if (i->connecting) {
        if (!t->deadline)
            return -EALREADY;
    } else {
        err_t r = tcp_connect(i->tcp, &ip, port, inet_connected);
        if (r)
            return result(r);
        update(s);
        i->connecting = true;
        i->deadline = sys_now() + 5000;
        net_pending = true;
        if (s->file.flags & NONBLOCK)
            return -EINPROGRESS;
    }
    t->deadline = 1;
    sleep_on_files(t, &s->file, NULL);
    return 0;
}
long inet_call(struct task *t, struct local *s, uint64_t *a)
{
    struct inet *i = s->inet;
    switch (a[8]) {
    case SYS_bind:
    case SYS_connect: {
        ip_addr_t ip;
        unsigned port;
        int r = address(t, i, a[1], a[2], &ip, &port);
        if (r)
            return r;
        if (a[8] == SYS_bind && port && port < 1024 && s->type != 3 && !net_capable(t, CAP_NET_BIND_SERVICE))
            return -EACCES;
        if (a[8] == SYS_bind)
            return bind_socket(s, ip, port);
        return connect_socket(t, s, ip, port);
    }
    case SYS_listen:
        return listen_socket(s, a[1]);
    case SYS_getsockname:
        return export_name(t, &s->name, a[1], a[2]);
    case SYS_getpeername:
        return i->connected ? export_name(t, &s->peer, a[1], a[2]) : -ENOTCONN;
    case SYS_setsockopt:
    case SYS_getsockopt:
        return inet_option(t, s, a);
    case SYS_shutdown:
        if (a[1] > 2)
            return -EINVAL;
        if (!i->connected && !s->listening)
            return -ENOTCONN;
        if (a[1] != 1) {
            s->rd = true;
            while (s->head) {
                struct message *m = s->head;
                s->head = m->next;
                if (s->type == STREAM)
                    inet_credit(s, m->size - m->offset);
                message_put(m);
            }
            s->tail = NULL;
            s->used = s->packets = 0;
        }
        if (a[1] && !s->wr) {
            if (s->type == STREAM && i->tcp && !s->listening) {
                err_t r = tcp_shutdown(i->tcp, 0, 1);
                if (r)
                    return result(r);
                net_pending = true;
            }
            s->wr = true;
        }
        unix_edge(s, POLL_ALL);
        return 0;
    default:
        return unix_io(t, &s->file, a);
    }
}
unsigned inet_room(struct local *s)
{
    if (!s->inet->tcp)
        return 0;
    unsigned available = s->inet->tcp->snd_buf; // tcp_sndbuf stops at 65535
    unsigned used = TCP_SND_BUF - available;
    if (used >= (unsigned)s->sndbuf)
        return 0;
    unsigned limit = s->sndbuf - used;
    return limit < available ? limit : available;
}
// As on Linux, a stream is writable again once the free space is at least half
// of what is still queued. A few acknowledged bytes are not worth a wakeup.
bool inet_writable(struct local *s)
{
    unsigned room = inet_room(s);
    return room && room >= (TCP_SND_BUF - s->inet->tcp->snd_buf) / 2;
}
int inet_events(struct local *s)
{
    struct inet *i = s->inet;
    if (s->listening)
        return (s->pending ? 1 : 0) | (s->rd ? 1 | RDHUP | 16 : 0);
    int mask = s->error || i->errors ? 8 : 0;
    if (s->head)
        mask |= 1;
    if (i->eof || s->rd)
        mask |= 1 | RDHUP;
    if (s->type != STREAM)
        return mask | 4;
    if (!i->tcp || ((i->eof || s->rd) && s->wr))
        mask |= 16;
    if (!i->connecting && (!i->tcp || s->wr || inet_writable(s)))
        mask |= 4;
    else
        i->starved = true;
    return mask;
}
long inet_send(struct task *t, struct local *s, struct msg *h, char *data, size_t n)
{
    struct inet *i = s->inet;
    if (s->error) {
        int e = s->error;
        s->error = 0;
        return -e;
    }
    if (s->wr || !i->ip)
        return -EPIPE;
    if (s->type == STREAM) {
        if (i->connecting)
            return -EAGAIN;
        if (!i->connected)
            return -EPIPE;
        if (!n)
            return 0;
        size_t space = inet_room(s);
        if (n >= space)
            i->starved = true;
        if (n > space)
            n = space;
        if (!n)
            return -EAGAIN;
        size_t done = 0;
        err_t r = ERR_OK;
        while (done < n) {
            size_t part = n - done < TCP_MSS ? n - done : TCP_MSS;
            r = tcp_write(i->tcp, data + done, part,
                          TCP_WRITE_FLAG_COPY | (done + part < n ? TCP_WRITE_FLAG_MORE : 0));
            if (r)
                break;
            done += part;
        }
        if (r == ERR_MEM)
            i->starved = inet_short = true;
        if (!done)
            return r == ERR_MEM ? -EAGAIN : result(r);
        n = done;
        tcp_output(i->tcp);
        net_pending = true;
        return n;
    }
    ip_addr_t ip;
    unsigned port;
    if (h->name) {
        int r = address(t, i, h->name, h->namelen, &ip, &port);
        if (!r)
            r = confine(s, &ip, false);
        if (r)
            return r;
    } else {
        if (!i->connected)
            return -EDESTADDRREQ;
        ip = i->ip->remote_ip;
        port = s->type == DGRAM ? i->udp->remote_port : 0;
    }
    if (IP_IS_V4(&ip) && ip4_addr_isbroadcast(ip_2_ip4(&ip), &eth) &&
        !ip_get_option(i->ip, SOF_BROADCAST))
        return -EACCES;
    // lwIP packet lengths include the IP and UDP headers in a u16_t.
    if (IP_IS_V6(&ip) && n > 65535 - 40 - 8)
        return -EMSGSIZE;
    if (s->type == 3 && (n < 8 || data[0] != 8 || data[1]))
        return i->ping ? -EINVAL : -EOPNOTSUPP;
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, n, PBUF_RAM);
    if (!p)
        return -ENOBUFS;
    pbuf_take(p, data, n);
    if (i->ping) {
        inet_ident(s, 0);
        inet_echo(i, p);
    }
    err_t r = s->type == DGRAM ? udp_sendto(i->udp, p, &ip, port) : raw_sendto(i->raw, p, &ip);
    pbuf_free(p);
    update(s);
    net_pending = true;
    return r ? result(r) : (long)n;
}
