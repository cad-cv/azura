// Interrupt controller of QEMU virt. The first call reads the device tree and
// picks GICv2, driven here with its GICv2m frame, or GICv3 in gicv3.c.
#include "gic.h"
#include <kernel/vfs.h>

#define GICC(offset) (*(volatile uint32_t *)(KBASE + 0x08010000UL + (offset)))
#define V2M(offset) (*(volatile uint32_t *)(KBASE + frame + (offset)))
static unsigned version;

// CPU 0 gets here first, before the others start.
static void detect(void)
{
    unsigned len, regs;
    const char *kind = fdt_find("intc@", "compatible", &len);
    const char *reg = fdt_find("intc@", "reg", &regs);
    GICD(0) = 0;
    if (kind && same(kind, "arm,gic-v3") && reg && regs >= 32) {
        version = 3;
        gicv3_init(fdt_cells(reg + 16, 2), fdt_cells(reg + 24, 2));
        return;
    }
    version = 2;
    GICD(0) = 1;
}

unsigned gic_version(void)
{
    if (!version)
        detect();
    return version;
}

void enable_spi(unsigned id)
{
    unsigned v = gic_version();
    ((volatile unsigned char *)&GICD(0x400))[id] = 0x80;
    if (v == 3)
        gicv3_route(id);
    else
        ((volatile unsigned char *)&GICD(0x800))[id] = 1;
    GICD(0x100 + 4 * (id / 32)) = 1u << (id % 32);
}

unsigned gic_cpus(void)
{
    return gic_version() == 3 ? gicv3_cpus() : (GICD(4) >> 5 & 7) + 1;
}

void gic_sgi(unsigned cpu)
{
    if (version == 3)
        gicv3_sgi(cpu);
    else
        GICD(0xf00) = 1u << (16 + cpu);
}

// Banked distributor registers and the CPU interface.
void gic_cpu(void)
{
    if (gic_version() == 3) {
        gicv3_cpu();
        return;
    }
    GICC(0) = 0;
    GICD(0x400 + (TIMER_IRQ & ~3)) = 0x80808080; // PPI priorities 28-31
    GICD(0x100) = 1u << TIMER_IRQ | 0xffff;      // and every SGI
    GICC(4) = 0xff; // priority mask
    GICC(0) = 1;
    asm volatile("dsb sy" ::: "memory");
}

// The GICv2 token also names the sender of an SGI.
uint32_t gic_ack(unsigned *id)
{
    uint32_t token = version == 3 ? gicv3_ack() : GICC(0x0c);
    *id = version == 3 ? token : token & 0x3ff;
    return token;
}

void gic_eoi(uint32_t token)
{
    asm volatile("dsb sy" ::: "memory");
    if (version == 3)
        gicv3_eoi(token);
    else
        GICC(0x10) = token;
}

// A write of the number to the frame raises that SPI, edge triggered.
static unsigned v2m_msi(uint64_t *address, uint32_t *data)
{
    static uintptr_t frame;
    static unsigned next, end;
    if (!frame) {
        unsigned len;
        const char *reg = fdt_find("v2m@", "reg", &len);
        if (!reg || len < 16)
            return 0;
        frame = fdt_cells(reg, 2);
        next = V2M(8) >> 16 & 0x3ff;
        end = next + (V2M(8) & 0x3ff);
    }
    if (next == end)
        return 0;
    unsigned id = next++;
    GICD(0xc00 + 4 * (id / 16)) |= 2u << (id % 16 * 2);
    enable_spi(id);
    *address = frame + 0x40;
    *data = id;
    return id;
}

unsigned gic_msi(unsigned function, uint64_t *address, uint32_t *data)
{
    return gic_version() == 3 ? its_msi(function, address, data) : v2m_msi(address, data);
}
