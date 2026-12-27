// ICMP echo sockets. inet_ident owns the echo identifier that ping sockets use
// as their port.
#include "internal.h"
#include <lwip/inet_chksum.h>

static bool ident_used(struct local *self, unsigned ident)
{
    for (struct local *s = locals; s; s = s->next)
        if (s != self && s->inet && s->inet->ping && s->inet->ident == ident)
            return true;
    return false;
}
// Port zero keeps an identifier already held or picks a free one.
int inet_ident(struct local *s, unsigned port)
{
    static uint16_t next;
    struct inet *i = s->inet;
    if (!i->ping || (!port && i->ident))
        return 0;
    if (port) {
        if (ident_used(s, port))
            return -EADDRINUSE;
        i->ident = port;
        return 0;
    }
    // The raw PCB pool is far smaller than the identifier space.
    do
        next++;
    while (!next || ident_used(s, next));
    i->ident = next;
    return 0;
}
// Linux replaces the caller's identifier and checksum on ping sockets.
void inet_echo(struct inet *i, struct pbuf *p)
{
    unsigned char *h = p->payload;
    h[2] = h[3] = 0;
    h[4] = i->ident >> 8;
    h[5] = i->ident;
    uint16_t sum = inet_chksum_pbuf(p);
    memcpy(h + 2, &sum, 2);
}
u8_t inet_icmp(void *arg, struct raw_pcb *pcb, struct pbuf *p, const ip_addr_t *ip)
{
    (void)pcb;
    struct local *s = arg;
    struct inet *i = s->inet;
    unsigned offset = (pbuf_get_at(p, 0) & 15) * 4;
    if (p->tot_len < offset + 8)
        return 0;
    unsigned type = pbuf_get_at(p, offset);
    if (i->ping) {
        unsigned ident = pbuf_get_at(p, offset + 4) << 8 | pbuf_get_at(p, offset + 5);
        if (!type && ident == i->ident)
            inet_enqueue(s, p, offset, ip, 0);
    } else if (type >= 32 || !(i->filter >> type & 1))
        inet_enqueue(s, p, 0, ip, 0);
    return 0;
}
