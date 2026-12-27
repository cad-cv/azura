// Modern virtio-net split rings. net_drain lends RX buffers to net_input until
// net_recycle, net_send reclaims TX without waiting for space. Without such a
// device another card may serve.
#include <kernel/virtio.h>
#include <kernel/net.h>
#include <kernel/vfs.h>
#include <lwip/pbuf.h>

#define N 128
#define HEADER 12
// Puts IP headers and TCP payloads on 8-byte boundaries, so they copy in words.
#define PAD 6
#define LOANS (N / 2) // more loans would starve the device
struct queue {
    struct {
        uint64_t addr;
        uint32_t len;
        uint16_t flags, next;
    } desc[N];
    volatile struct {
        uint16_t flags, index, id[N], event;
    } avail;
    volatile struct {
        uint16_t flags, index;
        struct {
            uint32_t id, len;
        } ring[N];
        uint16_t event;
    } used;
    uint16_t seen;
    unsigned char buf[N][1536];
};
static struct queue rx, tx;
static struct virtio device;
static unsigned free_ids[N], count, lent;
static bool draining, posted, queued;
static const struct net_lower *lower;
unsigned long rx_bytes, tx_bytes, rx_packets, tx_packets, tx_drops;

static void offer(struct queue *q, unsigned id)
{
    unsigned i = q->avail.index;
    q->avail.id[i % N] = id;
    barrier();
    q->avail.index = i + 1;
}
// Each notification leaves the guest. The device says when it needs none.
static void kick(struct queue *q, unsigned id)
{
    barrier();
    if (!(q->used.flags & 1))
        virtio_notify(&device, id);
}
bool net_probe(unsigned char *mac)
{
    unsigned at = 0;
    if (virtio_find(&device, VIRTIO_NET, &at)) {
        for (unsigned k = 0; k < 2; k++) {
            struct queue *q = k ? &tx : &rx;
            if (!virtio_queue(&device, k, N, q->desc, &q->avail, &q->used))
                return false;
            for (unsigned i = 0; i < N; i++) {
                q->desc[i].addr = physical(q->buf[i]) + PAD;
                q->desc[i].len = sizeof q->buf[i] - PAD;
                q->desc[i].flags = k ? 0 : 2;
                if (k)
                    free_ids[count++] = i;
                else
                    offer(q, i);
            }
        }
        for (unsigned i = 0; i < 6; i++)
            mac[i] = device.config[i];
        tx.avail.flags = 1; // net_send reclaims, no interrupts needed
        virtio_start(&device);
        virtio_notify(&device, 0);
        return true;
    }
    device.irq = 0;
    lower = ena_find(mac);
    return lower;
}
bool net_irq(unsigned id)
{
    if (lower)
        return lower->irq(id);
    if (!id || id != device.irq)
        return false;
    virtio_ack(&device);
    net_pending = true;
    return true;
}
static void reclaim(void)
{
    while (tx.seen != tx.used.index) {
        barrier();
        unsigned i = tx.used.ring[tx.seen++ % N].id;
        if (i < N && count < N)
            free_ids[count++] = i;
    }
}
bool net_send(struct pbuf *p)
{
    if (lower)
        return lower->send(p);
    unsigned len = p->tot_len;
    reclaim();
    if (!count || len > sizeof tx.buf[0] - PAD - HEADER) {
        tx_drops++;
        return false;
    }
    unsigned i = free_ids[--count];
    pbuf_copy_partial(p, tx.buf[i] + PAD + HEADER, len, 0);
    tx.desc[i].len = HEADER + len;
    offer(&tx, i);
    if (draining)
        queued = true; // one notification for all answers to a batch
    else
        kick(&tx, 1);
    tx_packets++;
    tx_bytes += len;
    return true;
}
void net_recycle(void *data)
{
    if (lower) {
        lower->recycle(data);
        return;
    }
    unsigned id = ((unsigned char *)data - rx.buf[0]) / sizeof rx.buf[0];
    lent--;
    offer(&rx, id);
    posted = true;
    if (!draining) {
        kick(&rx, 0);
        posted = false;
    }
}
void net_drain(void)
{
    if (lower) {
        lower->drain();
        return;
    }
    reclaim();
    uint16_t end = rx.used.index;
    draining = true;
    barrier();
    while (rx.seen != end) {
        unsigned j = rx.seen++ % N, i = rx.used.ring[j].id, len = rx.used.ring[j].len;
        if (i >= N)
            continue;
        if (len >= HEADER + 14 && len <= sizeof rx.buf[i] - PAD) {
            rx_packets++;
            rx_bytes += len - HEADER;
            bool lend = lent < LOANS;
            lent += lend;
            net_input(rx.buf[i] + PAD + HEADER, len - HEADER, lend);
            if (lend)
                continue;
        }
        offer(&rx, i);
        posted = true;
    }
    draining = false;
    if (posted)
        kick(&rx, 0);
    if (queued)
        kick(&tx, 1);
    posted = queued = false;
}
