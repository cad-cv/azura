// PCI Express through the windows that pci_find_host of the architecture
// reports, or ports. It keeps the buses and addresses of UEFI firmware, or
// numbers the buses and assigns 32-bit BARs itself. pci_interrupt sets up MSI-X
// or MSI, or falls back to the four shared INTx lines.
#include <kernel/driver.h>
#include <kernel/boot.h>
#include <arch/cpu.h>

static struct pci_host host;
static unsigned last_bus;
#define FUNCTIONS 256
static struct pci functions[FUNCTIONS];
static unsigned found;

static unsigned port_address(struct pci *p, unsigned offset)
{
    return 1U << 31 | p->bus << 16 | p->slot << 11 | p->function << 8 | offset;
}

uint32_t pci_read(struct pci *p, unsigned offset)
{
    if (!p->config)
        return pci_port_read(port_address(p, offset));
    return *(volatile uint32_t *)(p->config + offset);
}

void pci_write(struct pci *p, unsigned offset, uint32_t value)
{
    if (!p->config) {
        pci_port_write(port_address(p, offset), value);
        return;
    }
    *(volatile uint32_t *)(p->config + offset) = value;
    sync_device();
}

static uintptr_t reserve(size_t size)
{
    uintptr_t at = (host.memory + size - 1) & ~(size - 1);
    if (at < host.memory || at > host.end || size > host.end - at)
        return 0;
    host.memory = at + size;
    return at;
}

static void assign_bars(struct pci *p, unsigned count)
{
    for (unsigned i = 0; i < count; i++) {
        unsigned at = 0x10 + 4 * i;
        pci_write(p, at, ~0U);
        uint32_t mask = pci_read(p, at);
        bool wide = (mask & 7) == 4;
        if (!mask || (mask & 1)) { // absent, or an I/O port BAR nobody needs
            pci_write(p, at, 0);
            continue;
        }
        size_t size = -(uint64_t)(mask & ~15U) & 0xffffffff;
        p->bar[i] = size ? reserve(size < PAGE_SIZE ? PAGE_SIZE : size) : 0;
        p->bar_size[i] = p->bar[i] ? size : 0;
        pci_write(p, at, p->bar[i]);
        if (wide && ++i < count)
            pci_write(p, at + 4, 0);
    }
}

// What the firmware chose. Only the sizes are missing, and an address if it
// left one out.
static void find_bars(struct pci *p)
{
    for (unsigned i = 0; i < 6; i++) {
        unsigned at = 0x10 + 4 * i;
        uint32_t low = pci_read(p, at), high = 0;
        bool wide = (low & 7) == 4 && i < 5;
        pci_write(p, at, ~0U);
        uint64_t mask = pci_read(p, at) | ~0UL << 32;
        pci_write(p, at, low);
        if (wide) {
            high = pci_read(p, at + 4);
            pci_write(p, at + 4, ~0U);
            mask = (mask & ~0U) | (uint64_t)pci_read(p, at + 4) << 32;
            pci_write(p, at + 4, high);
        }
        size_t size = mask & 0xfffffff0 || wide ? -(mask & ~15UL) : 0;
        if (size && !(low & 1)) {
            uintptr_t pa = (low & ~15U) | (uint64_t)high << 32;
            if (!pa && size < 1UL << 32 && (pa = reserve(size < PAGE_SIZE ? PAGE_SIZE : size)))
                pci_write(p, at, pa);
            p->bar[i] = pa;
            p->bar_size[i] = pa ? size : 0;
        }
        i += wide;
    }
}

volatile void *pci_map(struct pci *p, unsigned bar)
{
    if (bar > 5 || !p->bar[bar])
        return NULL;
    map_device(p->bar[bar], p->bar_size[bar]);
    return direct(p->bar[bar]);
}

volatile void *pci_map_combining(struct pci *p, unsigned bar)
{
    if (bar > 5 || !p->bar[bar] || translate((uintptr_t)direct(p->bar[bar])) ||
        !map_combining(p->bar[bar], p->bar_size[bar]))
        return pci_map(p, bar);
    return direct(p->bar[bar]);
}

static void scan_bus(unsigned bus, unsigned above);

// The window behind a bridge starts and ends on a MiB boundary.
static void bridge(struct pci *p, unsigned line)
{
    if (last_bus + 1 >= host.buses)
        return;
    unsigned child = ++last_bus;
    pci_write(p, 0x18, p->bus | child << 8 | 0xffU << 16);
    host.memory = (host.memory + 0xfffff) & ~0xfffffUL;
    uintptr_t start = host.memory;
    pci_write(p, 4, 6);
    scan_bus(child, line);
    host.memory = (host.memory + 0xfffff) & ~0xfffffUL;
    pci_write(p, 0x18, p->bus | child << 8 | last_bus << 16);
    uint32_t window = host.memory > start
        ? (start >> 16 & 0xfff0) | ((host.memory - 1) & 0xfff00000) : 0xfff0;
    pci_write(p, 0x20, window);
    pci_write(p, 0x24, 0xfff0); // no prefetchable window
    pci_write(p, 0x1c, 0xf0);
}

// The next capability with this number after offset at, zero to start.
unsigned pci_capability(struct pci *p, unsigned id, unsigned at)
{
    unsigned next = at ? pci_read(p, at) >> 8 : pci_read(p, 4) >> 20 & 1 ? pci_read(p, 0x34) : 0;
    for (unsigned i = 0; i < 48 && (at = next & 0xfc); i++) {
        uint32_t head = pci_read(p, at);
        if ((head & 0xff) == id)
            return at;
        next = head >> 8;
    }
    return 0;
}

// Fill in and unmask one entry of an MSI-X table. The whole function is masked
// meanwhile, as in Linux. QEMU crashes with vfio-user if it is only enabled later.
static void entry_set(struct pci *p, unsigned x, uint32_t table, unsigned index, uint64_t address, uint32_t data)
{
    volatile uint32_t *entry = (volatile void *)((volatile char *)pci_map(p, table & 7) + (table & ~7U) + 16 * index);
    pci_write(p, 4, 0x406); // and no INTx
    pci_write(p, x, pci_read(p, x) | 3U << 30);
    entry[0] = address;
    entry[1] = address >> 32;
    entry[2] = data;
    entry[3] = 0;
    pci_write(p, x, (pci_read(p, x) & ~(1U << 30)) | 1U << 31);
}

unsigned pci_vector(struct pci *p, unsigned index)
{
    unsigned x = pci_capability(p, 0x11, 0);
    uint32_t table = x ? pci_read(p, x + 4) : 0, data;
    uint64_t address;
    if (!x || index > (pci_read(p, x) >> 16 & 0x7ff) || !pci_map(p, table & 7))
        return 0;
    unsigned irq = gic_msi(p->bus << 8 | p->slot << 3 | p->function, &address, &data);
    if (!irq)
        return 0;
    entry_set(p, x, table, index, address, data);
    return irq;
}

// One vector serves most functions. All other MSI-X entries stay masked, as
// they are after a reset.
static bool message(struct pci *p)
{
    unsigned x = pci_capability(p, 0x11, 0), m = x ? 0 : pci_capability(p, 5, 0);
    uint32_t table = x ? pci_read(p, x + 4) : 0, data;
    uint64_t address;
    if ((!x && !m) || (x && ((table & 7) > 5 || !p->bar[table & 7])))
        return false;
    unsigned irq = gic_msi(p->bus << 8 | p->slot << 3 | p->function, &address, &data);
    if (!irq)
        return false;
    if (x) {
        entry_set(p, x, table, 0, address, data);
    } else {
        uint32_t head = pci_read(p, m);
        bool wide = head & 1 << 23;
        pci_write(p, m + 4, address);
        if (wide)
            pci_write(p, m + 8, address >> 32);
        pci_write(p, m + (wide ? 12 : 8), data);
        if (head & 1 << 24) // vector masks
            pci_write(p, m + (wide ? 16 : 12), 0);
        pci_write(p, m, (head & ~(7U << 20)) | 1 << 16);
    }
    pci_write(p, 4, 0x406); // and no INTx
    p->irq = irq;
    return true;
}

// The interrupt of a function, a message if the machine can. Otherwise it is a
// line that others may share, which the caller enables once it can answer.
unsigned pci_interrupt(struct pci *p, bool *msi)
{
    if (!p->msi)
        p->msi = message(p);
    *msi = p->msi;
    return p->irq;
}

struct pci *pci_function(unsigned i)
{
    return i < found ? &functions[i] : NULL;
}

// Buses that were scanned, of the first segments.
static uint64_t seen[4096 / 64];

static uintptr_t config_of(unsigned bus)
{
    for (unsigned i = 0; i < host.nspaces; i++)
        if (bus >= host.space[i].first && bus <= host.space[i].last)
            return (uintptr_t)direct(host.space[i].base + ((uintptr_t)(bus & 0xff) << 20));
    return 0;
}

// Pins rotate by slot at every bridge on the way up to the host.
static void scan_bus(unsigned bus, unsigned above)
{
    uintptr_t config = config_of(bus);
    if (bus >= 4096 || (seen[bus / 64] >> bus % 64 & 1) || (!config && bus > 255))
        return;
    seen[bus / 64] |= 1UL << bus % 64;
    for (unsigned slot = 0; slot < 32; slot++)
        for (unsigned function = 0; function < 8; function++) {
            struct pci p = {.bus = bus, .slot = slot, .function = function};
            if (config)
                p.config = config + (slot << 15 | function << 12);
            uint32_t id = pci_read(&p, 0);
            if ((id & 0xffff) == 0xffff) {
                if (!function)
                    break;
                continue;
            }
            p.vendor = id;
            p.device = id >> 16;
            p.class = pci_read(&p, 8) >> 8;
            unsigned type = pci_read(&p, 12) >> 16 & 0xff;
            unsigned pin = pci_read(&p, 0x3c) >> 8 & 0xff;
            unsigned device = bus ? above >> 8 : slot, base = bus ? above & 0xff : 0;
            if (pin)
                p.irq = host.lines[device & 3][(pin - 1 + base + (bus ? slot : 0)) & 3];
#ifndef CONFIG_KTEST // keep the first record for tests/musl/klog.c
            klog(KERN_INFO, "pci %x:%x.%u %x:%x class=%x irq=%u", bus, slot,
                 function, (unsigned)p.vendor, (unsigned)p.device, p.class, p.irq);
#endif
            if (host.assigned) {
                unsigned child = pci_read(&p, 0x18) >> 8 & 0xff;
                if ((type & 0x7f) == 1 && child > (bus & 0xff)) {
                    // Firmware may only open the way to the disk it boots from. Without
                    // bus mastering here nothing below reaches memory.
                    pci_write(&p, 4, (pci_read(&p, 4) & 0xffff) | 6);
                    scan_bus((bus & ~0xffU) | child, device << 8 | (bus ? base + slot : 0));
                }
                else if (!(type & 0x7f) && p.class >> 16 != 6 && found < FUNCTIONS) {
                    uint32_t command = pci_read(&p, 4) & 0xffff;
                    pci_write(&p, 4, command & ~7U);
                    find_bars(&p);
                    pci_write(&p, 4, command | 6);
                    functions[found++] = p;
                }
                if (!function && !(type & 0x80))
                    break;
                continue;
            }
            pci_write(&p, 4, 0);
            if ((type & 0x7f) == 1) {
                assign_bars(&p, 2);
                bridge(&p, device << 8 | (bus ? base + slot : 0));
            } else if (p.class >> 8 != 0x0600) {
                assign_bars(&p, 6);
                pci_write(&p, 4, 6); // memory space and bus mastering
                if (found < FUNCTIONS)
                    functions[found++] = p;
            }
            if (!function && !(type & 0x80))
                break;
        }
}

void pci_scan(void)
{
    static bool scanned;
    if (scanned)
        return;
    scanned = true;
    if (!pci_find_host(&host))
        return;
    if (!host.assigned) {
        host.space[host.nspaces++] = (struct pci_space){host.config, 0, host.buses - 1};
        map_device(host.memory, host.end - host.memory);
    }
    for (unsigned i = 0; i < host.nspaces; i++) {
        struct pci_space *s = &host.space[i];
        map_device(s->base + ((uintptr_t)(s->first & 0xff) << 20), (size_t)(s->last - s->first + 1) << 20);
    }
    scan_bus(0, 0);
    if (!host.assigned)
        return;
    // More host bridges only show in AML code, so try the buses that no bridge
    // led to.
    for (unsigned i = 0; i < host.nspaces; i++)
        for (unsigned bus = host.space[i].first; bus <= host.space[i].last; bus++)
            scan_bus(bus, 0);
}
