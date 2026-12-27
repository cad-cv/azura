// An Elastic Network Adapter for QEMU, as Nitro instances have it: a vfio-user
// server that QEMU attaches with -device vfio-user-pci. Frames go to a second
// UNIX datagram socket (-netdev dgram). It is strict, a driver that breaks the
// protocol ends it with a message. SIGUSR1 makes it report a fatal error and
// stop until it is reset. ena_admin.c has the
// admin queue, vfio.c talks to QEMU. Usage: enadev socket frames peer [llq|host]
#include "enadev.h"
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static int net;
static struct sockaddr_un peer;
struct ring admin, async = {.phase = 1};
struct cq cqs[QUEUES];
struct sq sqs[QUEUES];
u32 groups;
u64 stats[4];
bool only_llq = true, host_info;
static bool dead;
static bool armed[VECTORS], news[VECTORS]; // queues that share a vector share its mask, as Linux relies on
static volatile sig_atomic_t failing;

static void on_signal(int number)
{
    (void)number;
    failing = 1;
}

// The device stays silent after an interrupt until the driver unmasks it.
static void notify(struct cq *c)
{
    if (!c->interrupts)
        return;
    news[c->vector] = true;
    if (!armed[c->vector])
        return;
    armed[c->vector] = news[c->vector] = false;
    interrupt(c->vector);
}

static void complete(struct cq *c, u8 *entry, unsigned phase_byte)
{
    entry[phase_byte] |= c->phase;
    char *to = dma(c->base + (u64)c->index * c->size, c->size);
    u32 last = get32(entry + (phase_byte & ~3u));
    memcpy(to, entry, phase_byte & ~3u);
    if ((phase_byte & ~3u) + 4 < c->size)
        memcpy(to + (phase_byte & ~3u) + 4, entry + (phase_byte & ~3u) + 4, c->size - (phase_byte & ~3u) - 4);
    __atomic_store_n((u32 *)(to + (phase_byte & ~3u)), last, __ATOMIC_RELEASE);
    if (++c->index == c->depth) {
        c->index = 0;
        c->phase ^= 1;
    }
}

static void event(unsigned group, unsigned syndrome, u32 data)
{
    unsigned depth = regs[0x34 / 4] & 0xffff;
    if (!(groups >> group & 1) || !depth || async.tail - async.head >= depth)
        return;
    u8 *e = (u8 *)dma(((u64)regs[0x3c / 4] << 32 | regs[0x38 / 4]) + async.tail % depth * 64, 64);
    memset(e + 8, 0, 56);
    put32(e + 16, data);
    put16(e, group);
    put16(e + 2, syndrome);
    __atomic_store_n((u32 *)(e + 4), async.phase, __ATOMIC_RELEASE);
    if (++async.tail % depth == 0)
        async.phase ^= 1;
    interrupt(0);
}

struct packet { u8 data[65536]; unsigned len; };

// One descriptor of a packet. Returns true for the last one.
static bool gather(struct sq *q, struct packet *p, const u8 *d, bool *first, const u8 *header, unsigned *id)
{
    u32 ctrl = get32(d), meta = get32(d + 4), high = get32(d + 12);
    if ((ctrl >> 24 & 1) != q->phase)
        die("transmit descriptor %u has the wrong phase", q->head);
    if (*first != !!(ctrl >> 26 & 1))
        die("transmit descriptor %u: first flag is wrong", q->head);
    *first = false;
    if (ctrl >> 23 & 1)
        return false;
    if (*id == ~0u) {
        *id = (ctrl >> 16 & 63) << 10 | meta >> 22;
        unsigned pushed = high >> 24;
        if (pushed && !header)
            pushed = 0; // a length the device may ignore
        if (pushed > 96)
            die("header of %u bytes", pushed);
        if (pushed)
            memcpy(p->data, header, pushed);
        p->len = pushed;
    }
    unsigned len = ctrl & 0xffff;
    if (p->len + len > sizeof p->data)
        die("packet too long");
    if (len)
        memcpy(p->data + p->len, dma((u64)(high & 0xffff) << 32 | get32(d + 8), len), len);
    p->len += len;
    return ctrl >> 27 & 1;
}

static void advance(struct sq *q)
{
    if (++q->head % q->depth == 0)
        q->phase ^= 1;
}

static void transmit(struct sq *q)
{
    if (dead)
        return;
    static struct packet p;
    while (q->head != q->tail) {
        bool first = true, last = false;
        unsigned id = ~0u;
        if (!q->llq)
            while (!last) {
                if (q->head == q->tail)
                    die("doorbell inside of a packet");
                last = gather(q, &p, (u8 *)dma(q->base + q->head % q->depth * 16, 16), &first, NULL, &id);
                advance(q);
            }
        for (unsigned entry = 0; q->llq && !last; entry++) {
            if (q->head == q->tail)
                die("doorbell inside of a packet");
            const u8 *e = device_memory + q->memory + q->head % q->depth * LLQ_ENTRY;
            for (unsigned i = 0; i < (entry ? 8 : 2) && !last; i++)
                last = gather(q, &p, e + 16 * i, &first, entry ? NULL : e + 32, &id);
            advance(q);
        }
        if (p.len < 14)
            die("frame of %u bytes", p.len);
        stats[0] += p.len;
        stats[1]++;
        sendto(net, p.data, p.len, MSG_DONTWAIT, (struct sockaddr *)&peer, sizeof peer);
        u8 entry[8] = {0};
        put16(entry, id);
        put16(entry + 6, q->head);
        complete(&cqs[q->cq], entry, 3);
    }
    notify(&cqs[q->cq]);
}

static void receive(void)
{
    static u8 frame[65536];
    ssize_t n;
    while ((n = recv(net, frame, sizeof frame, MSG_DONTWAIT)) > 0) {
        struct sq *q = sqs;
        while (q < sqs + QUEUES && (!q->used || q->tx || dead))
            q++;
        if (q == sqs + QUEUES)
            continue;
        struct cq *c = &cqs[q->cq];
        for (ssize_t at = 0; at < n;) {
            if (q->head == q->tail) {
                if (at)
                    die("receive ring ran out inside of a frame");
                break;
            }
            const u8 *d = (const u8 *)dma(q->base + q->head % q->depth * 16, 16);
            if ((d[3] & 1) != q->phase || (d[3] & 0x1c) != 0x1c)
                die("receive descriptor %u has flags %#x", q->head, d[3]);
            unsigned room = get16(d) ? get16(d) : 65536, len = n - at < room ? n - at : room;
            memcpy(dma((u64)get16(d + 12) << 32 | get32(d + 8), len), frame + at, len);
            u8 entry[16] = {0};
            entry[3] = (at ? 0 : 4) | (at + len == n ? 8 : 0);
            put16(entry + 4, len);
            put16(entry + 6, get16(d + 4));
            at += len;
            advance(q);
            complete(c, entry, 3);
            if (at == n) {
                stats[2] += n;
                stats[3]++;
                notify(c);
            }
        }
    }
}

void reset(void)
{
    memset(sqs, 0, sizeof sqs);
    memset(cqs, 0, sizeof cqs);
    memset(regs, 0, sizeof regs);
    memset(armed, 0, sizeof armed);
    memset(news, 0, sizeof news);
    admin.head = admin.tail = async.head = async.tail = groups = 0;
    async.phase = 1;
    host_info = dead = false;
    regs[0] = 10;
    regs[1] = 0x01000001;
    regs[2] = 10 << 1 | 48 << 8;
    regs[0x58 / 4] = 1; // ready
}

void store(u32 offset, u32 v)
{
    if (offset >= CQ_NODE)
        return;
    if (offset >= CQ_UNMASK) {
        struct cq *c = &cqs[(offset - CQ_UNMASK) / 4 % QUEUES];
        if (!c->used || !c->interrupts)
            die("unmasked a queue without interrupts");
        if (v >> 30 & 1) {
            armed[c->vector] = true;
            if (news[c->vector])
                notify(c);
        }
        return;
    }
    if (offset >= SQ_DOORBELL) {
        struct sq *q = &sqs[(offset - SQ_DOORBELL) / 4 % QUEUES];
        if (!q->used)
            die("doorbell of an unused queue");
        q->tail = v & 0xffff;
        q->head &= 0xffff;
        if (((q->tail - q->head) & 0xffff) > q->depth)
            die("doorbell runs ahead, %u after %u", q->tail, q->head);
        q->tail = q->head + ((q->tail - q->head) & 0xffff);
        q->tx ? transmit(q) : (void)0;
        return;
    }
    if (offset >= sizeof regs)
        return;
    regs[offset / 4] = v;
    switch (offset) {
    case 0x2c: commands(v); break;
    case 0x40:
        async.head = v; // the doorbell is ahead by the depth
        async.head -= regs[0x34 / 4] & 0xffff;
        if (!async.tail)
            event(0, 0, 1); // the link is up
        break;
    case 0x54:
        if (v & 1) {
            u32 low = regs[0x60 / 4], high = regs[0x64 / 4];
            reset();
            regs[0x60 / 4] = low;
            regs[0x64 / 4] = high;
            regs[0x58 / 4] = 8;
        } else
            regs[0x58 / 4] = 1;
        break;
    case 0x5c: {
        char *to = dma((u64)regs[0x64 / 4] << 32 | regs[0x60 / 4], 8);
        u32 reg = v >> 16;
        put32(to + 4, reg < sizeof regs ? regs[reg / 4] : ~0u);
        __atomic_store_n((u32 *)to, v, __ATOMIC_RELEASE);
        break;
    }
    }
}

int main(int argc, char **argv)
{
    if (argc < 4)
        die("usage: enadev socket frames peer [llq|host]");
    only_llq = argc < 5 || strcmp(argv[4], "host");
    forget_interrupts();
    put32(config, 0xec201d0f);
    put16(config + 6, 0x10); // capabilities
    config[0xb] = 2;         // class 020000
    put32(config + 0x18, 0xc); // BAR 2 is wide and prefetchable
    put32(config + 0x2c, 0xec201d0f);
    config[0x34] = 0x70;
    config[0x70] = 0x10; // PCI Express, an endpoint
    config[0x71] = 0xb0;
    put16(config + 0x72, 2);
    config[0xb0] = 0x11; // MSI-X, table and pending bits in BAR 1
    put16(config + 0xb2, VECTORS - 1);
    put32(config + 0xb4, 1);
    put32(config + 0xb8, 0x1f01);
    reset();
    signal(SIGUSR1, on_signal);
    struct sockaddr_un a = address(argv[1]), local = address(argv[2]);
    peer = address(argv[3]);
    unlink(argv[1]);
    unlink(argv[2]);
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    net = socket(AF_UNIX, SOCK_DGRAM, 0);
    setsockopt(net, SOL_SOCKET, SO_SNDBUF, &(int){1 << 20}, sizeof(int));
    if (bind(net, (struct sockaddr *)&local, sizeof local) || bind(listener, (struct sockaddr *)&a, sizeof a) || listen(listener, 1))
        die("bind: %s", strerror(errno));
    printf("ready\n");
    fflush(stdout);
    control = accept(listener, NULL, NULL);
    time_t beat = 0;
    for (;;) {
        struct pollfd p[2] = {{control, POLLIN, 0}, {net, POLLIN, 0}};
        poll(p, 2, 500);
        if (p[0].revents)
            message();
        if (p[1].revents)
            receive();
        if (failing) {
            failing = 0;
            event(1, 0, 0);
            dead = true;
            fprintf(stderr, "[enadev] broken\n");
        }
        time_t now = time(NULL);
        if (now != beat) {
            beat = now;
            if (!dead)
                event(4, 0, 0); // still alive
        }
    }
}
