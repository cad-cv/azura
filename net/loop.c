// Loopback without payload copies. inet_loop replaces lwIP's netif_loop_output:
// it copies the headers and lends the payload. inet_pin keeps a lent payload in
// the receive queue instead of copying it, inet_unpin gives it back.
#include "internal.h"
#include <lwip/ip.h>
#include <lwip/mem.h>
#include <lwip/prot/tcp.h>

#define SMALL 512        // below this one copy is cheaper than a loan
#define PIECES 8         // pbuf reference counts are 8 bits wide
#define PINNED (1 << 20) // unread payload that may stay in lwIP's 8 MiB arena
struct loan {
    struct pbuf_custom c;
    struct pbuf *base;
};
static unsigned pinned;

static void repay(struct pbuf *p)
{
    struct loan *l = (struct loan *)p;
    pbuf_free(l->base);
    mem_free(l);
}
// Bytes the receiver may modify: the IP and transport headers. Zero asks for
// a full copy.
static unsigned headers(struct pbuf *p)
{
    const unsigned char *h = p->payload;
    unsigned size, proto;
    if (p->tot_len < SMALL || pbuf_clen(p) > PIECES || p->len < 40)
        return 0;
    if (h[0] >> 4 == 4) {
        size = (h[0] & 15) * 4;
        proto = h[9];
        if ((h[6] & 0x3f) | h[7])
            return 0; // fragment
    } else {
        size = 40;
        proto = h[6];
    }
    if (proto == IP_PROTO_UDP)
        size += 8;
    else if (proto == IP_PROTO_TCP && p->len >= size + TCP_HLEN)
        size += (h[size + 12] >> 4) * 4;
    else
        return 0;
    return size <= p->len ? size : 0;
}
static struct pbuf *lend(struct pbuf *p, unsigned size)
{
    struct pbuf *r = pbuf_alloc(PBUF_LINK, size, PBUF_RAM);
    if (!r)
        return NULL;
    memcpy(r->payload, p->payload, size);
    for (struct pbuf *q = p; q; q = q->next, size = 0) {
        if (q->len == size)
            continue;
        struct loan *l = mem_malloc(sizeof *l);
        if (!l) {
            pbuf_free(r);
            return NULL;
        }
        l->c.custom_free_function = repay;
        l->base = p;
        unsigned len = q->len - size;
        pbuf_alloced_custom(PBUF_RAW, len, PBUF_REF, &l->c, (char *)q->payload + size, len);
        pbuf_ref(p);
        pbuf_cat(r, &l->c.pbuf);
    }
    return r;
}
// netif_poll hands the queue to ip_input from the network task.
err_t inet_loop(struct netif *n, struct pbuf *p)
{
    unsigned size = headers(p);
    struct pbuf *r = size ? lend(p, size) : pbuf_clone(PBUF_LINK, PBUF_RAM, p);
    if (!r)
        return ERR_MEM;
    if (n->loop_first)
        n->loop_last->next = r;
    else
        n->loop_first = r;
    while (r->next)
        r = r->next;
    n->loop_last = r;
    return ERR_OK;
}
bool inet_pin(struct message *m, struct pbuf *p, unsigned offset)
{
    while (p && offset >= p->len) {
        offset -= p->len;
        p = p->next;
    }
    if (!p || p->len - offset != m->size || pinned + m->size > PINNED ||
        !(p->flags & PBUF_FLAG_IS_CUSTOM) ||
        ((struct pbuf_custom *)p)->custom_free_function != repay)
        return false;
    pbuf_ref(p);
    pinned += m->size;
    m->owner = p;
    m->payload = (char *)p->payload + offset;
    return true;
}
void inet_unpin(struct message *m)
{
    pinned -= m->size;
    pbuf_free(m->owner);
}
