// NVMe controllers, like those of EBS volumes and instance stores. nvme_probe
// starts one with an admin queue and one queue for transfers that share an
// interrupt.
#include "nvme.h"
#include <kernel/boot.h>
#include <kernel/timer.h>
#include <kernel/virtio.h>
#include <arch/cpu.h>

#define ENTRIES 64 // of a queue, one page of commands
#define LIST 32    // addresses for one command
struct command {
    uint32_t head, space;
    uint64_t unused, meta, data[2];
    uint32_t arg[6];
};
_Static_assert(sizeof(struct command) == 64, "NVMe command");
struct result {
    uint32_t value, unused;
    uint16_t head, queue, id, status; // the lowest bit of status is the phase
};
struct queue {
    volatile struct command *commands;
    volatile struct result *results;
    volatile uint32_t *tail_bell, *head_bell;
    unsigned entries, tail, head, phase;
    bool rung;
};
struct nvme {
    struct nvme *next;
    volatile uint32_t *regs;
    unsigned index, irq, stride, limit; // limit is the most pages of one command
    uint64_t patience;
    struct queue admin, io;
    uint64_t idle;                   // commands that are not in use, a bit each
    struct nvme_job *owner[ENTRIES]; // of those that are
    uint64_t (*lists)[LIST];
    struct nvme_job *first, **last;
};
static struct nvme *controllers;

#define NREG(n, at) ((n)->regs[(at) / 4])

static uint64_t capabilities(struct nvme *n)
{
    return NREG(n, 0) | (uint64_t)NREG(n, 4) << 32;
}

static bool queue_new(struct nvme *n, struct queue *q, unsigned id, unsigned entries)
{
    uintptr_t pa = alloc_frames(2, 1);
    if (!pa)
        return false;
    memset(direct(pa), 0, 2 * PAGE_SIZE);
    *q = (struct queue){.commands = direct(pa), .results = direct(pa + PAGE_SIZE), .entries = entries, .phase = 1,
                        .tail_bell = &NREG(n, 0x1000 + 2 * id * n->stride),
                        .head_bell = &NREG(n, 0x1000 + (2 * id + 1) * n->stride)};
    return true;
}

static void push(struct queue *q, const struct command *c)
{
    q->commands[q->tail] = *c;
    q->tail = (q->tail + 1) % q->entries;
    q->rung = false;
}

static void ring(struct queue *q)
{
    if (q->rung)
        return;
    q->rung = true;
    sync_device();
    *q->tail_bell = q->tail;
}

// The oldest result that nobody has seen, copied out.
static bool pop(struct queue *q, struct result *r)
{
    volatile struct result *next = &q->results[q->head];
    if ((next->status & 1) != q->phase)
        return false;
    barrier();
    *r = *next;
    if (++q->head == q->entries) {
        q->head = 0;
        q->phase ^= 1;
    }
    return true;
}

static bool ready(struct nvme *n, unsigned on)
{
    uint64_t end = monotonic_ns() + n->patience;
    while ((NREG(n, 0x1c) & 1) != on) {
        if (NREG(n, 0x1c) == ~0U || (on && NREG(n, 0x1c) & 2) || monotonic_ns() > end)
            return false;
        cpu_relax();
    }
    return true;
}

// Admin commands only run while booting, one at a time.
static bool admin(struct nvme *n, unsigned op, unsigned space, uintptr_t data, unsigned a, unsigned b, uint32_t *value)
{
    struct result r;
    push(&n->admin, &(struct command){.head = op, .space = space, .data = {data}, .arg = {a, b}});
    ring(&n->admin);
    for (uint64_t end = monotonic_ns() + 10000000000; !pop(&n->admin, &r); cpu_relax())
        if (monotonic_ns() > end)
            return false;
    *n->admin.head_bell = n->admin.head;
    if (value)
        *value = r.value;
    return !(r.status >> 1);
}

static unsigned pages_of(const struct nvme_job *j)
{
    return (j->bytes + PAGE_SIZE - 1) / PAGE_SIZE;
}

// Turn jobs into commands while there are free ones.
static void issue(struct nvme *n)
{
    while (n->first && n->idle) {
        struct nvme_job *j = n->first;
        unsigned id = __builtin_ctzl(n->idle), count = pages_of(j) - j->sent;
        if (count > n->limit)
            count = n->limit;
        n->idle &= n->idle - 1;
        n->owner[id] = j;
        struct command c = {.head = j->op | id << 16, .space = j->space};
        if (count) {
            uint64_t sector = (j->at + j->sent * PAGE_SIZE) >> j->shift;
            unsigned bytes = j->bytes - j->sent * PAGE_SIZE;
            if (bytes > count * PAGE_SIZE)
                bytes = count * PAGE_SIZE;
            c.arg[0] = sector;
            c.arg[1] = sector >> 32;
            c.arg[2] = (bytes >> j->shift) - 1;
            c.data[0] = j->pages[j->sent];
            for (unsigned i = 1; i < count; i++)
                n->lists[id][i - 1] = j->pages[j->sent + i];
            c.data[1] = count == 1 ? 0 : count == 2 ? n->lists[id][0] : physical(n->lists[id]);
        }
        j->sent += count;
        j->left++;
        if (j->sent == pages_of(j) && !(n->first = j->next))
            n->last = &n->first;
        push(&n->io, &c);
    }
}

void nvme_submit(struct nvme *n, struct nvme_job *j)
{
    j->sent = j->left = j->status = 0;
    j->next = NULL;
    *n->last = j;
    n->last = &j->next;
    issue(n);
}

void nvme_kick(struct nvme *n)
{
    ring(&n->io);
}

void nvme_poll(struct nvme *n)
{
    struct result r;
    bool any = false;
    while (pop(&n->io, &r)) {
        any = true;
        *n->io.head_bell = n->io.head;
        struct nvme_job *j = r.id < ENTRIES ? n->owner[r.id] : NULL;
        if (!j)
            continue;
        n->owner[r.id] = NULL;
        n->idle |= 1UL << r.id;
        if (r.status >> 1)
            j->status = r.status >> 1;
        if (!--j->left && j->sent == pages_of(j))
            j->done(j); // which may submit more
    }
    if (any) {
        issue(n);
        ring(&n->io);
    }
}

static void waited(struct nvme_job *j)
{
    j->arg = NULL;
}

bool nvme_wait(struct nvme *n, struct nvme_job *j)
{
    j->done = waited;
    j->arg = j;
    nvme_submit(n, j);
    nvme_kick(n);
    for (uint64_t end = monotonic_ns() + 30000000000; j->arg; nvme_poll(n))
        if (monotonic_ns() > end)
            panic("nvme: no answer"); // it still owns the memory
    return !j->status;
}

bool nvme_irq(unsigned id)
{
    bool found = false;
    for (struct nvme *n = controllers; n; n = n->next)
        if (id && n->irq == id) {
            nvme_poll(n);
            found = true;
        }
    return found;
}

static bool start(struct nvme *n, struct pci *p)
{
    uint64_t cap = capabilities(n);
    unsigned entries = (cap & 0xffff) + 1 < ENTRIES ? (cap & 0xffff) + 1 : ENTRIES;
    if (cap == ~0UL || (cap >> 48 & 15)) // needs larger pages than ours
        return false;
    n->stride = 4 << (cap >> 32 & 15);
    n->patience = ((cap >> 24 & 255) + 1) * 500000000UL;
    // Firmware may have used it. Stopping also forgets the queues of others.
    NREG(n, 0x14) &= ~1U;
    if (!ready(n, 0) || !queue_new(n, &n->admin, 0, entries) || !queue_new(n, &n->io, 1, entries))
        return false;
    bool msi;
    n->irq = pci_interrupt(p, &msi);
    uint64_t at[2] = {physical((void *)n->admin.commands), physical((void *)n->admin.results)};
    NREG(n, 0x24) = (entries - 1) << 16 | (entries - 1);
    NREG(n, 0x28) = at[0];
    NREG(n, 0x2c) = at[0] >> 32;
    NREG(n, 0x30) = at[1];
    NREG(n, 0x34) = at[1] >> 32;
    NREG(n, 0x14) = 4 << 20 | 6 << 16 | 1; // the sizes of results and commands
    if (!ready(n, 1))
        return false;
    uint32_t queues;
    if (!admin(n, 9, 0, 0, 7, 0, &queues) || // one queue of each kind
        !admin(n, 5, 0, physical((void *)n->io.results), (entries - 1) << 16 | 1, 3, NULL) ||
        !admin(n, 1, 0, physical((void *)n->io.commands), (entries - 1) << 16 | 1, 1 << 16 | 1, NULL))
        return false;
    n->idle = entries < 64 ? (1UL << (entries - 1)) - 1 : ~0UL >> 1; // a full queue looks empty
    if (!msi && n->irq)
        enable_spi(n->irq);
    return true;
}

static void trim(char *to, const unsigned char *from, unsigned size)
{
    memcpy(to, from, size);
    while (size && (to[size - 1] == ' ' || !to[size - 1]))
        size--;
    to[size] = 0;
}

static void spaces(struct nvme *n, unsigned char *page, uint32_t *list)
{
    char model[41], serial[21];
    if (!admin(n, 6, 0, physical(page), 1, 0, NULL))
        return;
    trim(serial, page + 4, 20);
    trim(model, page + 24, 40);
    n->limit = page[77] && page[77] < 5 ? 1U << page[77] : LIST;
    if (!admin(n, 6, 0, physical(list), 2, 0, NULL)) { // before NVMe 1.1
        memset(list, 0, PAGE_SIZE);
        list[0] = 1;
    }
    for (unsigned i = 0; i < PAGE_SIZE / 4 && list[i]; i++) {
        if (!admin(n, 6, list[i], physical(page), 0, 0, NULL))
            continue;
        uint64_t sectors;
        uint32_t format;
        memcpy(&sectors, page, 8);
        memcpy(&format, page + 128 + 4 * (page[26] & 15), 4);
        unsigned shift = format >> 16 & 255;
        if (sectors && shift >= 9 && shift <= 12 && !(format & 0xffff))
            nvme_disk(n, n->index, list[i], shift, sectors, model, serial);
        else
            klog(KERN_WARN, "nvme%u: namespace %u has an unknown format", n->index, list[i]);
    }
}

void nvme_probe(struct pci *p)
{
    static unsigned count;
    static struct nvme **last = &controllers;
    struct nvme *n = kmalloc(sizeof *n);
    uintptr_t lists = alloc_frames(ENTRIES * sizeof *n->lists / PAGE_SIZE, 1), data = alloc_frames(2, 1);
    if (n && lists && data) {
        memset(n, 0, sizeof *n);
        n->regs = pci_map(p, 0);
        n->index = count;
        n->last = &n->first;
        n->lists = direct(lists);
        if (n->regs && p->bar_size[0] >= 0x2000 && start(n, p)) {
            count++;
            *last = n;
            last = &n->next;
            spaces(n, direct(data), direct(data + PAGE_SIZE));
            free_pages(data, 1);
            free_pages(data + PAGE_SIZE, 1);
            return;
        }
        if (n->regs)
            NREG(n, 0x14) &= ~1U;
    }
    // The device may still know the memory, so nothing is freed.
    klog(KERN_WARN, "nvme: controller %x:%x.%u does not start", p->bus, p->slot, p->function);
}

// Tell the controllers that power may go, and give them a moment.
void nvme_stop(void)
{
    for (struct nvme *n = controllers; n; n = n->next)
        NREG(n, 0x14) = (NREG(n, 0x14) & ~(3U << 14)) | 1 << 14;
    uint64_t end = monotonic_ns() + 1000000000;
    for (struct nvme *n = controllers; n; n = n->next)
        while ((NREG(n, 0x1c) >> 2 & 3) != 2 && monotonic_ns() < end)
            cpu_relax();
}
