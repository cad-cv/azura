// Packets of the Elastic Network Adapter. Transmit entries lie in the device
// where it asks for that, the first 96 bytes of a packet next to them. The
// receive ring interrupts once until net_drain has emptied it.
#include "ena.h"
#include <kernel/boot.h>
#include <kernel/net.h>
#include <kernel/timer.h>
#include <kernel/vfs.h>
#include <kernel/virtio.h>
#include <arch/cpu.h>
#include <lwip/pbuf.h>

#define BUFFER 1536
#define BUFFERS (ENA_RX - 1)  // a full ring would look empty
#define LOANS (BUFFERS / 2)   // the device stalls when few are left
#define BATCH 256             // packets before others get their turn
static unsigned char (*rx_data)[BUFFER], (*tx_data)[BUFFER];
static uint32_t (*tx_ram)[4], (*rx_ram)[4];
static volatile uint32_t (*tx_results)[2], (*rx_results)[4];
static struct ena_ring tx, rx;
static unsigned tx_tail, tx_seen, tx_told, rx_tail, rx_seen, rx_told; // count on without wrapping
static uint16_t tx_free[ENA_TX];
static unsigned tx_count, lent;
static bool loan[BUFFERS], draining, broken;
static unsigned irq;
static uint64_t retry;

#define FIRST (1U << 26)
#define LAST (1U << 27)
#define ASK (1U << 28) // for a completion

static uint32_t phase(unsigned at, unsigned size)
{
    return at / size & 1 ? 0 : 1U << 24;
}

static void offer(unsigned id)
{
    uint32_t *d = rx_ram[rx_tail % ENA_RX];
    uintptr_t pa = physical(rx_data[id]);
    d[1] = id;
    d[2] = pa;
    d[3] = pa >> 32;
    barrier();
    d[0] = BUFFER | phase(rx_tail, ENA_RX) | FIRST | LAST | ASK;
    rx_tail++;
}

static void tell(void)
{
    if (rx_told != rx_tail) {
        sync_device();
        *rx.bell = (rx_told = rx_tail) & 0xffff;
    }
    if (tx_told != tx_tail) {
        sync_device(); // also drains the write-combining buffers
        *tx.bell = (tx_told = tx_tail) & 0xffff;
    }
}

static bool start(void)
{
    memset(tx_ram, 0, ENA_TX * 16);
    memset(rx_ram, 0, ENA_RX * 16);
    memset((void *)tx_results, 0, ENA_TX * 8);
    memset((void *)rx_results, 0, ENA_RX * 16);
    tx_tail = tx_seen = tx_told = rx_tail = rx_seen = rx_told = tx_count = 0;
    if (!ena_start(&tx, &rx))
        return false;
    while (tx_count < ENA_TX - 1) {
        tx_free[tx_count] = tx_count;
        tx_count++;
    }
    for (unsigned i = 0; i < BUFFERS; i++)
        if (!loan[i])
            offer(i);
    tell();
    *rx.unmask = 1U << 30;
    return true;
}

static void reclaim(void)
{
    for (; (tx_results[tx_seen % ENA_TX][0] & 1U << 24) == phase(tx_seen, ENA_TX); tx_seen++) {
        barrier();
        unsigned id = tx_results[tx_seen % ENA_TX][0] & 0xffff;
        if (id < ENA_TX - 1 && tx_count < ENA_TX - 1)
            tx_free[tx_count++] = id;
    }
}

// The first descriptor only says that there are no offloads.
static void write_device(unsigned id, struct pbuf *p, unsigned len)
{
    uint64_t entry[ENA_ENTRY / 8] = {0};
    uint32_t *d = (uint32_t *)entry, turn = phase(tx_tail, ENA_TX);
    unsigned head = len < ENA_HEADER ? len : ENA_HEADER;
    uintptr_t pa = physical(tx_data[id]);
    pbuf_copy_partial(p, d + 8, head, 0);
    if (len > head)
        pbuf_copy_partial(p, tx_data[id], len - head, head);
    d[0] = 1U << 23 | 1U << 21 | 1U << 20 | 1U << 14 | turn | FIRST;
    d[4] = (len - head) | turn | LAST | ASK;
    d[5] = id << 22;
    d[6] = len > head ? pa : 0;
    d[7] = (len > head ? pa >> 32 & 0xffff : 0) | head << 24;
    volatile uint64_t *to = tx.memory + tx_tail % ENA_TX * (ENA_ENTRY / 8);
    for (unsigned i = 0; i < ENA_ENTRY / 8; i++)
        to[i] = entry[i];
    tx_tail++;
}

static void write_ram(unsigned id, struct pbuf *p, unsigned len)
{
    uint32_t *d = tx_ram[tx_tail % ENA_TX];
    uintptr_t pa = physical(tx_data[id]);
    pbuf_copy_partial(p, tx_data[id], len, 0);
    d[1] = id << 22;
    d[2] = pa;
    d[3] = (pa >> 32 & 0xffff) | (len < ENA_HEADER ? len : ENA_HEADER) << 24;
    barrier();
    d[0] = len | phase(tx_tail, ENA_TX) | FIRST | LAST | ASK;
    tx_tail++;
}

static bool send(struct pbuf *p)
{
    unsigned len = p->tot_len;
    reclaim();
    if (broken || !tx_count || len > BUFFER) {
        tx_drops++;
        return false;
    }
    unsigned id = tx_free[--tx_count];
    tx.memory ? write_device(id, p, len) : write_ram(id, p, len);
    if (!draining || (tx.burst && tx_tail - tx_told >= tx.burst))
        tell();
    tx_packets++;
    tx_bytes += len;
    return true;
}

static void recycle(void *data)
{
    unsigned id = ((unsigned char *)data - rx_data[0]) / BUFFER;
    lent--;
    loan[id] = false;
    if (broken)
        return;
    offer(id);
    // The device has plenty, so a register access can cover several.
    if (!draining && rx_tail - rx_told >= 16)
        tell();
}

static void restart(void)
{
    if (monotonic_ns() < retry)
        return;
    klog(KERN_WARN, "ena: device needs a reset");
    broken = !start();
    retry = broken ? monotonic_ns() + 2000000000 : 0;
}

static void drain(void)
{
    if (broken || !ena_watch())
        restart();
    if (broken)
        return;
    reclaim();
    draining = true;
    unsigned left = BATCH;
    static bool skip; // the rest of a frame that did not fit
    for (; left && (rx_results[rx_seen % ENA_RX][0] & 1U << 24) == phase(rx_seen, ENA_RX); left--, rx_seen++) {
        barrier();
        volatile uint32_t *r = rx_results[rx_seen % ENA_RX];
        uint32_t flags = r[0];
        unsigned len = r[1] & 0xffff, id = r[1] >> 16;
        if (id >= BUFFERS)
            continue;
        bool whole = (flags & FIRST) && (flags & LAST) && !skip && len >= 14 && len <= BUFFER;
        skip = !(flags & LAST);
        if (!whole) {
            offer(id);
            continue;
        }
        rx_packets++;
        rx_bytes += len;
        bool lend = lent < LOANS;
        lent += lend;
        loan[id] = lend;
        net_input(rx_data[id], len, lend);
        if (!lend)
            offer(id);
    }
    draining = false;
    tell();
    if (left)
        *rx.unmask = 1U << 30; // interrupts at once if something came meanwhile
    else
        net_pending = true;
}

static bool interrupt(unsigned id)
{
    if (!irq || id != irq)
        return false;
    net_pending = true;
    return true;
}

static void *pages(size_t bytes)
{
    size_t count = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    uintptr_t pa = alloc_frames(count, 1);
    return pa ? memset(direct(pa), 0, count * PAGE_SIZE) : NULL;
}

const struct net_lower *ena_find(unsigned char *mac)
{
    static const struct net_lower lower = {send, recycle, drain, interrupt};
    struct pci *p;
    pci_scan();
    for (unsigned i = 0; (p = pci_function(i)); i++) {
        if (p->vendor != 0x1d0f || (p->device != 0xec20 && p->device != 0xec21))
            continue;
        ena_probe(p, mac);
        if (!(mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5])) {
            klog(KERN_WARN, "ena: device does not answer");
            continue;
        }
        rx_data = pages(BUFFERS * BUFFER);
        tx_data = pages(ENA_TX * BUFFER);
        tx_ram = pages(ENA_TX * 16);
        rx_ram = pages(ENA_RX * 16);
        tx_results = pages(ENA_TX * 8);
        rx_results = pages(ENA_RX * 16);
        irq = pci_vector(p, 1); // 0 is for the admin queue
        if (!rx_data || !tx_data || !tx_ram || !rx_ram || !tx_results || !rx_results || !irq)
            return NULL;
        tx = (struct ena_ring){.entries = physical(tx_ram), .results = physical((void *)tx_results), .size = ENA_TX};
        rx = (struct ena_ring){.entries = physical(rx_ram), .results = physical((void *)rx_results), .size = ENA_RX};
        if (!start()) {
            klog(KERN_WARN, "ena: device does not start");
            return NULL;
        }
        klog(KERN_INFO, "ena: %x:%x:%x:%x:%x:%x irq=%u%s", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], irq,
             tx.memory ? " LLQ" : "");
        return &lower;
    }
    return NULL;
}
