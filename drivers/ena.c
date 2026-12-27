// Bring-up of an Elastic Network Adapter: reset, admin queue, features, one pair
// of queues. ena_probe finds out about it, ena_start sets it going, and
// ena_watch reads its events, where a lasting silence means that it is stuck.
#include "ena.h"
#include <kernel/boot.h>
#include <kernel/disk.h>
#include <kernel/net.h>
#include <kernel/smp.h>
#include <kernel/timer.h>
#include <kernel/virtio.h>
#include <arch/cpu.h>

enum { CAPS = 0x08, COMMANDS = 0x10, ANSWERS = 0x20, COMMAND_BELL = 0x2c, EVENTS_SIZE = 0x34, EVENTS = 0x38,
       EVENT_BELL = 0x40, MASK = 0x4c, CONTROL = 0x54, STATUS = 0x58 };
#define DEPTH 32
#define KEEP_ALIVE 4
#define SILENCE 10000000000UL // the device speaks once a second

struct command {
    uint16_t id;
    uint8_t op, phase;
    union {
        struct { uint8_t direction, unused; uint16_t placement, results, depth; uint32_t at[2]; } send;
        struct { uint8_t interrupts, words; uint16_t depth; uint32_t vector, at[2]; } results;
        struct { uint32_t buffer[3]; uint8_t flags, feature, version, unused; uint32_t data[11]; } feature;
        uint32_t words[15];
    };
};
struct answer {
    uint16_t id;
    uint8_t status, phase;
    uint32_t extended;
    uint32_t data[14];
};
struct event {
    uint16_t group, syndrome;
    uint32_t phase, time[2], data[12];
};
_Static_assert(sizeof(struct command) == 64 && sizeof(struct answer) == 64 && sizeof(struct event) == 64, "64 bytes");

static struct command commands[DEPTH] __attribute__((aligned(PAGE_SIZE)));
static volatile struct answer answers[DEPTH] __attribute__((aligned(PAGE_SIZE)));
static volatile struct event events[DEPTH] __attribute__((aligned(PAGE_SIZE)));
static struct {
    uint32_t type;
    char system[128];
    uint32_t distribution;
    char version[32];
    uint32_t number, driver, networking[2];
    uint16_t spec, function, cpus, unused;
    uint32_t features;
} host __attribute__((aligned(PAGE_SIZE)));
static volatile uint32_t *regs;
static volatile char *memory;
static size_t memory_size;
static unsigned issued, seen;
static uint64_t heard;
static uint16_t function;

static void set_base(unsigned reg, const volatile void *p)
{
    regs[reg / 4] = physical((const void *)p);
    regs[reg / 4 + 1] = physical((const void *)p) >> 32;
}

static bool wait_status(uint32_t mask, uint32_t want)
{
    uint64_t end = monotonic_ns() + ((regs[CAPS / 4] >> 1 & 31) + 1) * 100000000UL;
    while ((regs[STATUS / 4] & mask) != want)
        if (monotonic_ns() > end)
            return false;
    return true;
}

// One command at a time. The answer is valid until the next one.
static const volatile struct answer *ask(struct command *c)
{
    unsigned i = issued % DEPTH, phase = !(issued / DEPTH & 1);
    c->id = i;
    c->phase = phase;
    commands[i] = *c;
    barrier();
    regs[COMMAND_BELL / 4] = ++issued & 0xffff;
    for (uint64_t end = monotonic_ns() + 3000000000; (answers[i].phase & 1) != phase; cpu_relax())
        if (monotonic_ns() > end)
            return NULL;
    barrier();
    return answers[i].status ? NULL : &answers[i];
}

static bool get_feature(unsigned id, uint32_t *out, unsigned words)
{
    const volatile struct answer *a = ask(&(struct command){.op = 8, .feature = {.feature = id}});
    for (unsigned i = 0; a && i < words; i++)
        out[i] = a->data[i];
    return a;
}

static bool set_feature(unsigned id, const uint32_t *data, unsigned words)
{
    struct command c = {.op = 9, .feature = {.feature = id}};
    memcpy(c.feature.data, data, words * 4);
    return ask(&c);
}

static bool reset(void)
{
    if (regs[STATUS / 4] == ~0U || !wait_status(1, 1))
        return false;
    regs[CONTROL / 4] = 1;
    if (!wait_status(8, 8))
        return false;
    regs[CONTROL / 4] = 0;
    if (!wait_status(8, 0) || !wait_status(1, 1))
        return false;
    issued = 0;
    memset((void *)answers, 0, sizeof answers);
    memset((void *)events, 0, sizeof events);
    set_base(COMMANDS, commands);
    regs[COMMANDS / 4 + 2] = 64 << 16 | DEPTH;
    set_base(ANSWERS, answers);
    regs[ANSWERS / 4 + 2] = 64 << 16 | DEPTH;
    regs[MASK / 4] = 1; // events are polled
    set_base(EVENTS, events);
    regs[EVENTS_SIZE / 4] = 64 << 16 | DEPTH;
    seen = 0;
    host.type = 5; // the systems it knows have numbers, this one is for small drivers
    memcpy(host.system, "Azura", 6);
    memcpy(host.version, "0.1", 4);
    host.driver = 2;
    host.spec = 0x200;
    host.function = function;
    host.cpus = cpu_count;
    set_feature(28, (uint32_t[]){physical(&host), physical(&host) >> 32, 0, 0, 0}, 5);
    return true;
}

// Newer devices want descriptors and headers written into their own memory.
// Take the layout that every one of them has.
static bool device_ring(struct ena_ring *tx)
{
    uint32_t v[8];
    tx->memory = NULL;
    if (!memory || !get_feature(4, v, 8) || !v[0] || v[1] < ENA_TX || !(v[2] & 1) || !(v[3] & 1) || !(v[4] & 2) ||
        !(v[5] & 2))
        return false;
    tx->burst = v[7] & 2 ? (v[7] >> 16) / ENA_ENTRY : 0;
    return set_feature(4, (uint32_t[]){0, 0, 1 << 16, 1 << 16, 2 << 16, 2 << 16, 0, 1 | (tx->burst ? 2 : 0)}, 8);
}

static bool queue(struct ena_ring *q, bool tx, bool llq)
{
    struct command c = {.op = 3, .results = {.interrupts = tx ? 0 : 1 << 5, .words = tx ? 2 : 4, .depth = q->size,
                                             .vector = 1, .at = {q->results, q->results >> 32}}};
    const volatile struct answer *a = ask(&c);
    if (!a)
        return false;
    unsigned id = a->data[0] & 0xffff;
    q->unmask = regs + a->data[3] / 4;
    c = (struct command){
        .op = 1,
        .send = {
            .direction = tx ? 1 << 5 : 2 << 5, .placement = 0x100 | (llq ? 3 : 1), .results = id, .depth = q->size}};
    if (!llq) {
        c.send.at[0] = q->entries;
        c.send.at[1] = q->entries >> 32;
    }
    if (!(a = ask(&c)))
        return false;
    q->bell = regs + a->data[1] / 4;
    if (llq) {
        if (a->data[2] > memory_size || memory_size - a->data[2] < q->size * ENA_ENTRY)
            return false;
        q->memory = (volatile uint64_t *)(memory + a->data[2]);
    }
    return true;
}

bool ena_start(struct ena_ring *tx, struct ena_ring *rx)
{
    if (!reset())
        return false;
    bool llq = device_ring(tx);
    uint32_t v[2] = {1500};
    set_feature(14, v, 1);
    if (get_feature(26, v, 2)) {
        v[0] &= 1 << 1 | 1 << KEEP_ALIVE; // fatal errors
        v[1] = v[0];
        heard = set_feature(26, v, 2) && (v[0] & 1 << KEEP_ALIVE) ? monotonic_ns() : 0;
    }
    if (!queue(tx, true, llq) || !queue(rx, false, false))
        return false;
    regs[EVENT_BELL / 4] = DEPTH;
    return true;
}

bool ena_watch(void)
{
    bool fatal = false, any = false;
    for (; (events[seen % DEPTH].phase & 1) != (seen / DEPTH & 1); seen++) {
        barrier();
        any = true;
        fatal |= events[seen % DEPTH].group == 1;
    }
    if (any) {
        regs[EVENT_BELL / 4] = seen + DEPTH;
        heard = heard ? monotonic_ns() : 0;
    }
    return !fatal && (!heard || monotonic_ns() - heard < SILENCE);
}

void ena_probe(struct pci *p, unsigned char *mac)
{
    uint32_t v[9];
    regs = pci_map(p, 0);
    memory = pci_map_combining(p, 2);
    memory_size = p->bar_size[2];
    function = p->bus << 8 | p->slot << 3 | p->function;
    memset(mac, 0, 6);
    if (!regs)
        klog(KERN_WARN, "ena: no registers");
    else if (!reset())
        klog(KERN_WARN, "ena: no reset, status=%x caps=%x", regs[STATUS / 4], regs[CAPS / 4]);
    else if (!get_feature(1, v, 9))
        klog(KERN_WARN, "ena: no reply to commands, status=%x answer=%x", regs[STATUS / 4],
             *(volatile uint32_t *)&answers[(issued - 1) % DEPTH]);
    else
        memcpy(mac, v + 6, 6);
}
