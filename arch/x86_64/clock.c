// The time stamp counter is the clock. clock_setup finds its frequency from the
// hypervisor, the CPU or by watching the PIT.
#include <kernel/boot.h>
#include <kernel/mm.h>
#include <kernel/timer.h>
#include <kernel/vdso.h>
#include "boot.h"

uint64_t tsc_frequency;

// kvmclock says how it turns ticks into nanoseconds.
static uint64_t from_kvm(void)
{
    static volatile struct {
        uint32_t version, pad;
        uint64_t tsc, system;
        uint32_t scale;
        int8_t shift;
        uint8_t flags, pad2[2];
    } time __attribute__((aligned(64)));
    struct cpuid id = cpuid(0x40000000, 0);
    if (id.b != 0x4b4d564b || id.c != 0x564b4d56 || !(cpuid(0x40000001, 0).a & 8))
        return 0;
    wrmsr(0x4b564d01, physical((void *)&time) | 1);
    uint32_t scale = time.scale;
    int shift = time.shift;
    wrmsr(0x4b564d01, 0);
    if (!scale)
        return 0;
    uint64_t hz = (1000000000UL << 32) / scale;
    return shift < 0 ? hz << -shift : hz >> shift;
}

static uint64_t from_pit(void)
{
    outb(0x61, (inb(0x61) & ~2) | 1); // gate on, speaker off
    outb(0x43, 0xb0);
    outb(0x42, 59659 & 255); // 50 ms
    outb(0x42, 59659 >> 8);
    uint64_t start = counter_read();
    while (!(inb(0x61) & 32))
        ;
    return (counter_read() - start) * 20;
}

void clock_setup(void)
{
    uint64_t hz = from_kvm();
    if (!hz && cpuid(0, 0).a >= 0x15) {
        struct cpuid r = cpuid(0x15, 0);
        hz = r.a && r.b ? (uint64_t)r.c * r.b / r.a : 0;
    }
    tsc_frequency = hz ? hz : from_pit();
    clock_scale(tsc_frequency);
}

static unsigned cmos(unsigned reg)
{
    outb(0x70, reg);
    return inb(0x71);
}

static unsigned decimal(unsigned v, bool binary)
{
    return binary ? v : (v >> 4) * 10 + (v & 15);
}

uint64_t rtc_seconds(void)
{
    unsigned v[6], again[6];
    static const unsigned char reg[6] = {0, 2, 4, 7, 8, 9};
    do {
        while (cmos(10) & 128)
            ;
        for (unsigned i = 0; i < 6; i++)
            v[i] = cmos(reg[i]);
        for (unsigned i = 0; i < 6; i++)
            again[i] = cmos(reg[i]);
    } while (memcmp(v, again, sizeof v));
    unsigned status = cmos(11);
    bool binary = status & 4, pm = !(status & 2) && (v[2] & 128);
    unsigned hour = decimal(v[2] & 127, binary);
    if (!(status & 2))
        hour = hour % 12 + (pm ? 12 : 0);
    long year = 2000 + decimal(v[5], binary), month = decimal(v[4], binary);
    // Days since 1970 with years that start in March.
    year -= month < 3;
    long days = 365 * year + year / 4 - year / 100 + year / 400 + (153 * (month + (month < 3 ? 9 : -3)) + 2) / 5 +
                decimal(v[3], binary) - 1 - 719468;
    return days * 86400 + hour * 3600 + decimal(v[1], binary) * 60 + decimal(v[0], binary);
}
