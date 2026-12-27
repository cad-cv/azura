// lwIP raw callbacks transfer payloads to M17 message queues.
// PCB ownership ends on error, TIME_WAIT or final file release.
#include "internal.h"

void inet_name(struct local *s, struct name *n, const ip_addr_t *ip, unsigned port)
{
    ip_addr_t shown = *ip;
    if (s->net->slot && IP_IS_V4(ip) && ip_addr_isloopback(ip))
        ip_2_ip4(&shown)->addr &= lwip_htonl(0xff00ffff);
    ip = &shown;
    if (s->inet->v6) {
        struct ipv6 a = {.family = 10, .port = lwip_htons(port)};
        if (IP_IS_V6(ip)) {
            memcpy(a.ip, ip_2_ip6(ip)->addr, 16);
            if (ip6_addr_islinklocal(ip_2_ip6(ip)))
                a.scope = 2;
        } else if (!ip_addr_isany(ip)) {
            a.ip[2] = lwip_htonl(0xffff);
            a.ip[3] = ip_2_ip4(ip)->addr;
        }
        memcpy(&n->addr, &a, sizeof a);
        n->len = sizeof a;
    } else {
        struct ipv4 a = {2, lwip_htons(port), ip_2_ip4(ip)->addr, {0}};
        memcpy(&n->addr, &a, sizeof a);
        n->len = sizeof a;
    }
}

#define PAGE_ROOM (3968 - sizeof(struct message)) // the heap needs the rest
// Short segments share a page, so they use up neither memory nor packets.
static bool append(struct local *s, struct pbuf *p)
{
    struct message *m = s->tail;
    if (s->type != STREAM || !m || m->room < p->tot_len)
        return false;
    pbuf_copy_partial(p, m->data + m->size, p->tot_len, 0);
    m->size += p->tot_len;
    m->room -= p->tot_len;
    s->used += p->tot_len;
    return true;
}
// Queue p from offset on. Raw sockets keep the IP header, others skip it.
bool inet_enqueue(struct local *s, struct pbuf *p, unsigned offset, const ip_addr_t *ip,
                  unsigned port)
{
    if (s->rd)
        return true;
    if (s->used >= (unsigned)s->rcvbuf)
        return false;
    if (append(s, p))
        goto wake;
    if (s->packets >= 1024)
        return false;
    struct message head = {.refs = 1, .size = p->tot_len - offset}, *m;
    bool lent = inet_pin(&head, p, offset);
    if (s->type == STREAM && !lent && head.size < PAGE_ROOM)
        head.room = PAGE_ROOM - head.size;
    m = kmalloc(sizeof *m + (lent ? 0 : head.size + head.room));
    if (!m) {
        if (lent)
            inet_unpin(&head);
        return false;
    }
    *m = head;
    if (s->inet->recvttl && s->type != STREAM && !ip_current_is_v6())
        m->ttl = IPH_TTL(ip4_current_header());
    inet_name(s, &m->name, ip, port);
    if (!lent)
        pbuf_copy_partial(p, m->data, m->size, offset);
    if (s->tail)
        s->tail->next = m;
    else
        s->head = m;
    s->tail = m;
    s->used += m->size;
    s->packets++;
wake:
    unix_edge(s, POLL_IN);
    return true;
}
static void datagram(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *ip,
                     u16_t port)
{
    (void)pcb;
    inet_enqueue(arg, p, 0, ip, port);
    pbuf_free(p);
}
static void tcp_detach_callbacks(struct tcp_pcb *pcb)
{
    tcp_arg(pcb, NULL);
    tcp_err(pcb, NULL);
    tcp_recv(pcb, NULL);
    tcp_sent(pcb, NULL);
}
static err_t received(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
    struct local *s = arg;
    if (!p) {
        s->inet->eof = true;
        if (s->wr) {
            tcp_detach_callbacks(pcb);
            s->inet->tcp = NULL;
        }
        unix_edge(s, POLL_ALL);
        return ERR_OK;
    }
    if (err != ERR_OK)
        return err;
    if (!inet_enqueue(s, p, 0, &pcb->remote_ip, pcb->remote_port))
        return ERR_MEM;
    if (s->rd)
        tcp_recved(pcb, p->tot_len);
    pbuf_free(p);
    return ERR_OK;
}
static err_t sent(void *arg, struct tcp_pcb *pcb, u16_t len)
{
    struct local *s = arg;
    (void)pcb;
    (void)len;
    // Like SOCK_NOSPACE: acknowledged data is an edge only after a full buffer.
    if (s && s->inet->starved && inet_writable(s)) {
        s->inet->starved = false;
        unix_edge(s, POLL_OUT);
    }
    return ERR_OK;
}
static void failed(void *arg, err_t err)
{
    struct local *s = arg;
    struct inet *i = s->inet;
    i->tcp = NULL;
    if (err != ERR_CLSD)
        s->error = i->connecting ? (err == ERR_RST ? 111 : 110) : 104;
    i->connecting = false;
    i->eof = true;
    unix_edge(s, POLL_ALL);
}
static void tcp_attach_callbacks(struct local *s, struct tcp_pcb *pcb)
{
    s->inet->tcp = pcb;
    tcp_arg(pcb, s);
    tcp_recv(pcb, received);
    tcp_sent(pcb, sent);
    tcp_err(pcb, failed);
}
err_t inet_connected(void *arg, struct tcp_pcb *pcb, err_t err)
{
    struct local *s = arg;
    if (err != ERR_OK)
        return err;
    // The unscaled window of a SYN stops at 65535. Half of that is an odd segment
    // size, and one odd segment misaligns all later copies.
    if (pcb->snd_wnd_max == 65535)
        pcb->snd_wnd_max++;
    inet_name(s, &s->peer, &pcb->remote_ip, pcb->remote_port);
    inet_name(s, &s->name, &pcb->local_ip, pcb->local_port);
    s->inet->connecting = false;
    s->inet->connected = true;
    unix_edge(s, POLL_ALL);
    return ERR_OK;
}
err_t inet_accept(void *arg, struct tcp_pcb *pcb, err_t err)
{
    struct local *l = arg;
    if (!pcb || err != ERR_OK)
        return ERR_MEM;
    if (l->rd || l->pending >= l->backlog)
        return ERR_MEM;
    struct inet *i = kmalloc(sizeof *i);
    if (!i)
        return ERR_MEM;
    struct local *s = socket_alloc(l->net, STREAM, 0);
    if (!s) {
        kfree(i);
        return ERR_MEM;
    }
    *i = (struct inet){0};
    i->v6 = l->inet->v6;
    i->v6only = l->inet->v6only;
    s->inet = i;
    s->queued = true;
    s->file.refs++;
    s->rcvbuf = l->rcvbuf;
    s->sndbuf = l->sndbuf;
    if (l->last)
        l->last->sibling = s;
    else
        l->first = s;
    l->last = s;
    l->pending++;
    unix_edge(l, POLL_IN);
    tcp_attach_callbacks(s, pcb);
    return inet_connected(s, pcb, ERR_OK);
}
int inet_create(struct local *s, int protocol, bool v6)
{
    bool ping = s->type == DGRAM && protocol == 1 && !v6;
    if (ping)
        s->type = 3;
    if ((s->type == STREAM && protocol && protocol != 6) ||
        (s->type == DGRAM && protocol && protocol != 17) || (s->type == 3 && (v6 || protocol != 1)))
        return -EPROTONOSUPPORT;
    struct inet *i = s->inet = kmalloc(sizeof *i);
    if (!i)
        return -ENOMEM;
    *i = (struct inet){0};
    i->v6 = v6;
    i->ping = ping;
    ip_addr_t any;
    ip_addr_set_any_val(v6, any);
    inet_name(s, &s->name, &any, 0);
    if (s->type == STREAM) {
        struct tcp_pcb *pcb = tcp_new_ip_type(IP_GET_TYPE(&any));
        if (pcb)
            tcp_attach_callbacks(s, pcb);
    } else if (s->type == DGRAM) {
        i->udp = udp_new_ip_type(v6 ? IPADDR_TYPE_ANY : IPADDR_TYPE_V4);
        if (i->udp)
            udp_recv(i->udp, datagram, s);
    } else {
        i->raw = raw_new(1);
        if (i->raw)
            raw_recv(i->raw, inet_icmp, s);
    }
    return i->ip ? 0 : -ENOBUFS;
}
void inet_release(struct local *s)
{
    struct inet *i = s->inet;
    if (i->ip) {
        if (s->type == DGRAM)
            udp_remove(i->udp);
        else if (s->type == 3)
            raw_remove(i->raw);
        else if (s->listening) {
            tcp_arg(i->tcp, NULL);
            tcp_accept(i->tcp, NULL);
            tcp_close(i->tcp);
        } else {
            tcp_detach_callbacks(i->tcp);
            if (s->queued || s->used || i->connecting || (s->linger[0] && !s->linger[1]) ||
                tcp_close(i->tcp) != ERR_OK)
                tcp_abort(i->tcp);
        }
        net_pending = true;
    }
    inet_errors_drop(i);
    kfree(i);
    s->inet = NULL;
}
bool inet_short;
void inet_tick(void)
{
    if (inet_short) {
        inet_short = false;
        for (struct local *s = locals; s; s = s->next)
            if (s->inet && s->inet->starved)
                edges_wake(&s->edges);
    }
    for (struct local *s = locals; s; s = s->next) {
        struct inet *i = s->inet;
        if (i && i->connecting && (int32_t)(sys_now() - i->deadline) >= 0)
            tcp_abort(i->tcp);
    }
}
void inet_credit(struct local *s, unsigned n)
{
    if (s->inet->tcp) {
        tcp_recved(s->inet->tcp, n);
        net_pending = true;
    }
}
bool inet_eof(struct local *s) { return s->inet->eof; }
