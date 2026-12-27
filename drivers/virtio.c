// Shared virtio discovery and queue setup on the 32 MMIO slots of QEMU virt
// and on PCI. Callers publish buffers before virtio_start.
#include <kernel/driver.h>
#include <kernel/virtio.h>

#define SLOTS VIRTIO_MMIO_SLOTS
#define VREG(off) v->mmio[(off) / 4]
#define C8(off) v->common[off]
#define C16(off) *(volatile uint16_t *)(v->common + (off))
#define C32(off) *(volatile uint32_t *)(v->common + (off))

static void set_status(struct virtio *v, unsigned status)
{
    barrier();
    if (v->mmio)
        VREG(0x70) = status;
    else
        C8(0x14) = status;
}

static unsigned status(struct virtio *v)
{
    return v->mmio ? VREG(0x70) : C8(0x14);
}

static uint32_t offered(struct virtio *v, unsigned word)
{
    if (v->mmio) {
        VREG(0x14) = word;
        return VREG(0x10);
    }
    C32(0) = word;
    return C32(4);
}

static void accept(struct virtio *v, unsigned word, uint32_t features)
{
    if (v->mmio) {
        VREG(0x24) = word;
        VREG(0x20) = features;
    } else {
        C32(8) = word;
        C32(12) = features;
    }
}

static bool negotiate(struct virtio *v, unsigned type)
{
    set_status(v, 0);
    for (unsigned i = 0; status(v); i++) // a PCI device resets in its own time
        if (i == 1000000)
            return false;
    set_status(v, 3);
    if (!(offered(v, 1) & 1))
        return false;
    accept(v, 1, 1);
    uint32_t want = 0, need = 0;
    if (type == VIRTIO_NET) {
        need = 1u << 5; // MAC
        want = 1u << 16; // STATUS
    } else if (type == VIRTIO_BLK)
        need = 1u << 9; // FLUSH
    uint32_t have = offered(v, 0);
    if ((have & need) != need)
        return false;
    accept(v, 0, have & (need | want));
    set_status(v, 11);
    return status(v) & 8;
}

static bool probe_mmio(struct virtio *v, unsigned slot, unsigned type)
{
    v->mmio = (void *)(KBASE + VIRTIO_MMIO_BASE + slot * 512);
    if (VREG(0) != 0x74726976 || VREG(4) != 2 || VREG(8) != type)
        return false;
    v->config = (volatile unsigned char *)v->mmio + 0x100;
    v->irq = 48 + slot;
    return true;
}

// Vendor capabilities say in which BAR each group of registers lies.
static bool probe_pci(struct virtio *v, struct pci *p, unsigned type)
{
    if (p->vendor != 0x1af4 || p->device < 0x1000 || p->device > 0x107f ||
        type != (p->device >= 0x1040 ? p->device - 0x1040U : pci_read(p, 0x2c) >> 16))
        return false;
    for (unsigned at = 0; (at = pci_capability(p, 9, at));) {
        uint32_t head = pci_read(p, at), bar = pci_read(p, at + 4) & 0xff;
        uint32_t offset = pci_read(p, at + 8);
        volatile unsigned char *base = pci_map(p, bar);
        if (!base || offset >= p->bar_size[bar])
            continue;
        base += offset;
        switch (head >> 24) {
        case 1: v->common = base; break;
        case 2:
            v->notify = base;
            v->step = pci_read(p, at + 16);
            break;
        case 3: v->isr = base; break;
        case 4: v->config = base; break;
        }
    }
    v->pci = p;
    return v->common && v->notify && v->isr;
}

bool virtio_find(struct virtio *v, unsigned type, unsigned *cursor)
{
    pci_scan();
    for (;;) {
        unsigned at = (*cursor)++;
        *v = (struct virtio){0};
        struct pci *p = at < SLOTS ? NULL : pci_function(at - SLOTS);
        if (at >= SLOTS && !p) {
            *cursor = at;
            return false;
        }
        if (!(p ? probe_pci(v, p, type) : probe_mmio(v, at, type)) || !negotiate(v, type))
            continue;
        if (p && type != VIRTIO_RNG)
            v->irq = pci_interrupt(p, &v->msi);
        if (v->msi)
            C16(0x10) = 0; // configuration changes share the one vector
        return true;
    }
}

static void address(volatile uint32_t *reg, const volatile void *p)
{
    reg[0] = physical((const void *)p);
    reg[1] = physical((const void *)p) >> 32;
}

bool virtio_queue(struct virtio *v, unsigned index, unsigned count,
                  const volatile void *desc, const volatile void *avail, const volatile void *used)
{
    if (v->mmio) {
        VREG(0x30) = index;
        if (VREG(0x34) < count)
            return false;
        VREG(0x38) = count;
        address(&VREG(0x80), desc);
        address(&VREG(0x90), avail);
        address(&VREG(0xa0), used);
        barrier();
        VREG(0x44) = 1;
        return true;
    }
    C16(0x16) = index;
    if (index > 1 || C16(0x18) < count)
        return false;
    C16(0x18) = count;
    if (v->msi) {
        C16(0x1a) = 0;
        if (C16(0x1a))
            return false; // no memory for the vector
    }
    v->doorbell[index] = C16(0x1e);
    address(&C32(0x20), desc);
    address(&C32(0x28), avail);
    address(&C32(0x30), used);
    barrier();
    C16(0x1c) = 1;
    return true;
}

void virtio_start(struct virtio *v)
{
    if (v->irq && !v->msi)
        enable_spi(v->irq);
    set_status(v, 15);
}

void virtio_notify(struct virtio *v, unsigned queue)
{
    barrier();
    if (v->mmio)
        VREG(0x50) = queue;
    else
        *(volatile uint16_t *)(v->notify + v->doorbell[queue] * v->step) = queue;
}

void virtio_ack(struct virtio *v)
{
    if (v->mmio)
        VREG(0x64) = VREG(0x60);
    else if (!v->msi)
        (void)*v->isr; // reading releases the line
    barrier();
}
