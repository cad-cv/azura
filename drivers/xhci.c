// xHCI controller: registers, command, event and transfer rings. Commands and
// control transfers poll the event ring. Class drivers queue the rest with
// usb_transfer and hear of the outcome in done(), called from xhci_irq.
// Contexts are in xhci_context.c.
#include "xhci.h"
#include <kernel/boot.h>
#include <kernel/virtio.h>

static volatile uint32_t *op, *runtime, *doorbells;
static unsigned irq, ports, slots;
unsigned xhci_context;   // context size in bytes
unsigned xhci_streams;
uint64_t *xhci_contexts; // DCBAA
static struct ring commands, events;
static unsigned command_code, command_slot;
static bool command_done;
static uint64_t command_at; // an answer to an earlier one that timed out does not count
static void *bounce;

#define OP(offset) op[(offset) / 4]
#define RT(offset) runtime[(offset) / 4]

static void write64(volatile uint32_t *regs, uint64_t value)
{
    regs[0] = value;
    regs[1] = value >> 32;
}

uintptr_t xhci_page(void)
{
    uintptr_t pa = alloc_pages(1);
    if (pa)
        memset(direct(pa), 0, PAGE_SIZE);
    return pa;
}

bool ring_init(struct ring *r)
{
    uintptr_t pa = xhci_page();
    if (!pa)
        return false;
    r->trb = direct(pa);
    r->index = 0;
    r->cycle = 1;
    return true;
}

// The cycle bit hands an entry over, so it is written last.
static void put(struct ring *r, uint64_t param, uint32_t status, uint32_t control)
{
    volatile struct trb *t = r->trb + r->index;
    t->param = param;
    t->status = status;
    barrier();
    t->control = control | r->cycle;
    if (++r->index == RING_SIZE - 1) {
        t = r->trb + r->index;
        t->param = physical((void *)r->trb);
        t->status = 0;
        barrier();
        t->control = TRB(6) | 2 | (control & 16) | r->cycle; // link, toggle, chain
        r->index = 0;
        r->cycle ^= 1;
    }
}

static void doorbell(unsigned slot, unsigned target)
{
    sync_device();
    doorbells[slot] = target;
}

static void transfer_event(uint32_t status, uint32_t control)
{
    unsigned slot = control >> 24, dci = control >> 16 & 31, code = status >> 24;
    for (unsigned i = 0; i < USB_DEVICES; i++) {
        struct usb_device *u = usb_devices + i;
        if (!u->present || u->slot != slot)
            continue;
        if (dci == 1 && u->waiting) {
            u->code = code;
            if (code != CC_SUCCESS && code != CC_SHORT)
                u->waiting = 0;
            else if (--u->waiting)
                u->left = status & 0xffffff; // data stage, status follows
        } else if (u->polled && dci == u->polled) {
            u->polled = 0;
            u->code = code;
            u->left = status & 0xffffff;
        } else if (u->driver && u->driver->done)
            u->driver->done(u, dci, code, status & 0xffffff);
        return;
    }
}

static void drain(bool any)
{
    volatile struct trb *t = events.trb + events.index;
    while ((t->control & 1) == events.cycle) {
        barrier();
        uint32_t status = t->status, control = t->control;
        uint64_t param = t->param;
        if (++events.index == RING_SIZE) {
            events.index = 0;
            events.cycle ^= 1;
        }
        t = events.trb + events.index;
        any = true;
        switch (control >> 10 & 63) {
        case 32: transfer_event(status, control); break;
        case 33:
            if (param != command_at)
                break;
            command_code = status >> 24;
            command_slot = control >> 24;
            command_done = true;
            break;
        case 34: usb_ports_changed(); break;
        default: break; // host controller or bandwidth events
        }
    }
    if (any)
        write64(&RT(0x38), physical((void *)t) | 8);
}

void xhci_poll(void) { drain(false); }

bool xhci_irq(unsigned id)
{
    if (!op || id != irq)
        return false;
    OP(4) = 8;           // event interrupt
    RT(0x20) |= 1;       // pending, write one to clear
    (void)RT(0x20);
    // A poll may have taken the event already. Until this write clears the busy
    // flag the controller sends no further message.
    drain(true);
    return true;
}

void usb_delay(unsigned ms)
{
    uint64_t end = monotonic_ns() + ms * 1000000UL;
    while (monotonic_ns() < end)
        xhci_poll();
}

unsigned xhci_command(uint64_t param, uint32_t status, uint32_t control, unsigned *slot)
{
    command_done = false;
    command_at = physical((void *)(commands.trb + commands.index));
    put(&commands, param, status, control);
    doorbell(0, 0);
    uint64_t end = monotonic_ns() + 1000000000;
    while (!command_done)
        if (xhci_poll(), !command_done && monotonic_ns() > end)
            return CC_TIMEOUT;
    if (slot)
        *slot = command_slot;
    return command_code;
}

int usb_control(struct usb_device *u, unsigned type, unsigned request, unsigned value,
                unsigned index, void *data, unsigned size)
{
    struct ring *r = &u->rings[1];
    bool in = type & 0x80;
    if (u->failed || size > PAGE_SIZE)
        return -1;
    if (!in && size)
        memcpy(bounce, data, size);
    uint64_t setup = type | request << 8 | (uint64_t)value << 16 | (uint64_t)index << 32 |
                     (uint64_t)size << 48;
    put(r, setup, 8, TRB(2) | 64 | (size ? in ? 3U << 16 : 2U << 16 : 0));
    if (size)
        put(r, physical(bounce), size, TRB(3) | (in ? 1U << 16 | 4 : 0) | 32);
    put(r, 0, 0, TRB(4) | 32 | (in && size ? 0 : 1U << 16));
    // The data stage reports the length, the status stage the outcome.
    u->left = 0;
    u->waiting = size ? 2 : 1;
    doorbell(u->slot, 1);
    uint64_t end = monotonic_ns() + 1000000000;
    while (u->waiting) {
        xhci_poll();
        if (u->waiting && monotonic_ns() > end) {
            u->waiting = 0;
            u->failed = true; // never answers, give the device up
            xhci_command(0, 0, TRB(15) | u->slot << 24 | 1 << 16, NULL); // bounce is shared
            return -CC_TIMEOUT;
        }
    }
    if (u->code != CC_SUCCESS && u->code != CC_SHORT) {
        usb_recover(u, 1);
        return -(int)u->code;
    }
    size -= u->left <= size ? u->left : size;
    if (in && size)
        memcpy(data, bounce, size);
    return size;
}

// One transfer of physical segments. No TRB may cross a 64 KiB boundary.
bool usb_transfer(struct usb_device *u, unsigned dci, const struct segment *s, unsigned count)
{
    if (u->failed || !u->present || !u->rings[dci].trb)
        return false;
    for (unsigned i = 0; i < count; i++) {
        uintptr_t pa = s[i].pa;
        unsigned left = s[i].size;
        do {
            unsigned part = 0x10000 - (pa & 0xffff);
            if (part > left)
                part = left;
            left -= part;
            unsigned rest = count - i - 1 + (left + 0xffff) / 0x10000;
            put(&u->rings[dci], pa, part | (rest > 31 ? 31 : rest) << 17,
                TRB(1) | (rest ? 16 : 32));
            pa += part;
        } while (left);
    }
    doorbell(u->slot, dci | (u->rings[dci].streams ? 1U << 16 : 0));
    return true;
}

unsigned xhci_ports(void) { return ports; }
uint32_t xhci_port(unsigned port) { return OP(0x3f0 + 16 * port); }
void xhci_port_write(unsigned port, uint32_t value) { OP(0x3f0 + 16 * port) = value; }

static bool wait_for(unsigned offset, uint32_t mask, uint32_t value)
{
    uint64_t end = monotonic_ns() + 1000000000;
    while ((OP(offset) & mask) != value)
        if (monotonic_ns() > end)
            return false;
    return true;
}

// Take the controller from firmware, if there is any.
static void handoff(volatile uint32_t *cap)
{
    unsigned at = cap[4] >> 16;
    while (at) {
        uint32_t c = cap[at];
        if ((c & 0xff) == 1) {
            cap[at] = c | 1 << 24;
            uint64_t end = monotonic_ns() + 1000000000;
            while (cap[at] & 1 << 16 && monotonic_ns() < end) {
            }
            cap[at + 1] = 0xe0000000; // no more SMIs
        }
        unsigned next = c >> 8 & 0xff;
        at = next ? at + next : 0;
    }
}

static bool start(volatile uint32_t *cap)
{
    unsigned length = cap[0] & 0xff, params = cap[1], more = cap[2];
    slots = params & 0xff;
    ports = params >> 24;
    xhci_context = cap[4] & 4 ? 64 : 32;
    xhci_streams = cap[4] >> 12 & 15;
    doorbells = cap + (cap[5] & ~3U) / 4;
    runtime = cap + (cap[6] & ~31U) / 4;
    op = cap + length / 4;
    handoff(cap);
    OP(0) &= ~1U;
    if (!wait_for(4, 1, 1))
        return false;
    OP(0) |= 2;
    if (!wait_for(0, 2, 0) || !wait_for(4, 1 << 11, 0))
        return false;
    uintptr_t table = xhci_page(), segments = xhci_page(), page = xhci_page();
    if (!table || !segments || !page || !ring_init(&commands) || !ring_init(&events))
        return false;
    xhci_contexts = direct(table);
    bounce = direct(page);
    unsigned scratch = (more >> 27 & 31) | (more >> 21 & 31) << 5;
    if (scratch) {
        uintptr_t list = xhci_page();
        if (!list || scratch > PAGE_SIZE / 8)
            return false;
        for (unsigned i = 0; i < scratch; i++)
            if (!(((uint64_t *)direct(list))[i] = xhci_page()))
                return false;
        xhci_contexts[0] = list;
    }
    OP(0x38) = slots;
    write64(&OP(0x30), table);
    write64(&OP(0x18), physical((void *)commands.trb) | 1);
    struct trb *segment = direct(segments);
    segment->param = physical((void *)events.trb);
    segment->status = RING_SIZE;
    sync_device();
    RT(0x28) = 1;
    write64(&RT(0x38), physical((void *)events.trb));
    write64(&RT(0x30), segments);
    RT(0x24) = 160; // at most one interrupt every 40 us
    RT(0x20) = 3;
    OP(0) |= 1 | 4;
    return wait_for(4, 1, 0);
}

void xhci_probe(struct pci *p)
{
    if (op || !p->bar[0])
        return;
    bool msi;
    irq = pci_interrupt(p, &msi); // QEMU wants MSI-X on before the interrupter
    if (!start((void *)pci_map(p, 0))) {
        klog(KERN_WARN, "xhci: controller does not start");
        op = NULL;
        return;
    }
    klog(KERN_INFO, "xhci: %u ports, %u slots, irq=%u", ports, slots, irq);
    usb_delay(1); // let ports report what is connected
    for (unsigned port = 1; port <= ports; port++)
        xhci_port_write(port, 1 << 9);
    usb_ports_changed();
    usb_ports_work();
    if (!msi)
        enable_spi(irq);
}

void xhci_work(void)
{
    if (!op)
        return;
    usb_ports_work();
    volume_work();
}

bool xhci_active(void)
{
    return op;
}

void xhci_tick(void)
{
    if (op)
        hid_tick(), disk_tick();
}
