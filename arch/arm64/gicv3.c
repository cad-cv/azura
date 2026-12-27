// GICv3 distributor, redistributors and the system register CPU interface.
// All interrupts are group 1. SPIs go to CPU 0 by affinity routing. The CPUs
// of QEMU virt have affinity 0.0.0.N, as cpu_on assumes as well.
#include "gic.h"
#include <kernel/vfs.h>

#define ICC(op1, crn, crm, op2) "s3_" #op1 "_" #crn "_" #crm "_" #op2
#define IAR1 ICC(0, c12, c12, 0)
#define EOIR1 ICC(0, c12, c12, 1)
#define CTLR ICC(0, c12, c12, 4)
#define SRE ICC(0, c12, c12, 5)
#define IGRPEN1 ICC(0, c12, c12, 7)
#define SGI1R ICC(0, c12, c11, 5)
#define PMR ICC(0, c4, c6, 0)
#define WRITE(reg, v) asm volatile("msr " reg ", %0" :: "r"((uint64_t)(v)) : "memory")
#define ISB() asm volatile("isb" ::: "memory")
#define GICR(base, offset) (*(volatile uint32_t *)(KBASE + (base) + (offset)))
#define FRAME 0x20000UL // the RD and SGI pages of one CPU
#define ARE 0x10

static uintptr_t first;
static unsigned count;

static void settled(void)
{
    while (GICD(0) >> 31) { // a register write is still on its way
    }
}

void gicv3_init(uintptr_t redistributors, unsigned long size)
{
    first = redistributors;
    settled();
    GICD(0) = ARE;
    settled();
    unsigned lines = 32 * ((GICD(4) & 31) + 1);
    for (unsigned id = 32; id < lines && id < 1020; id += 32)
        GICD(0x80 + id / 8) = ~0U; // group 1
    GICD(0) = ARE | 2;
    settled();
    do
        count++;
    while (!(GICR(first + (count - 1) * FRAME, 8) & 1 << 4) && (count + 1) * FRAME <= size);
}

unsigned gicv3_cpus(void) { return count; }

static uintptr_t own(void)
{
    uint64_t mpidr;
    asm volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    uint32_t affinity = (mpidr >> 32 & 0xff) << 24 | (mpidr & 0xffffff);
    for (unsigned i = 0; i < count; i++)
        if (GICR(first + i * FRAME, 12) == affinity)
            return first + i * FRAME;
    return 0;
}

uintptr_t gicv3_boot_redistributor(void) { return first; }

void gicv3_cpu(void)
{
    uintptr_t base = own(), sgi = base + 0x10000;
    if (!base)
        return; // no interrupts, smp_start gives this CPU up
    GICR(base, 0x14) &= ~2U; // awake
    while (GICR(base, 0x14) & 4) {
    }
    GICR(sgi, 0x80) = ~0U; // group 1
    for (unsigned i = 0; i < 32; i += 4)
        GICR(sgi, 0x400 + i) = 0x80808080;
    GICR(sgi, 0x100) = 1U << TIMER_IRQ | 0xffff;
    WRITE(SRE, 7);
    ISB();
    WRITE(PMR, 0xff);
    WRITE(CTLR, 0); // EOI also deactivates
    WRITE(IGRPEN1, 1);
    ISB();
}

uint32_t gicv3_ack(void)
{
    uint64_t v;
    asm volatile("mrs %0, " IAR1 "\n dsb sy" : "=r"(v) :: "memory");
    return v & 0xffffff;
}

void gicv3_eoi(uint32_t token)
{
    WRITE(EOIR1, token);
    ISB();
}

void gicv3_sgi(unsigned cpu)
{
    asm volatile("dsb ishst" ::: "memory");
    WRITE(SGI1R, 1U << cpu);
    ISB();
}

void gicv3_route(unsigned id)
{
    *(volatile uint64_t *)&GICD(0x6000 + 8 * id) = 0;
}
