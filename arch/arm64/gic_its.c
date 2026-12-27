// GICv3 interrupt translation service. A PCI function writes its event number
// to the ITS, which looks the function up and raises an LPI on CPU 0. Each
// function gets event 0 only.
#include "gic.h"
#include <kernel/vfs.h>

#define ITS(offset) (*(volatile uint32_t *)(KBASE + its + (offset)))
#define FIRST_LPI 8192
#define LPIS 64
#define DEVICES 4096 // function numbers on the first 16 buses
#define SHARED (1UL << 10 | 7UL << 59) // inner shareable, cached
static uintptr_t its;
static uint64_t collector; // CPU 0 as the commands name it
static uint64_t *commands;
static unsigned write_at, used;
static unsigned char *config; // priority and enable bit of each LPI
static bool failed;

static void put64(volatile uint32_t *reg, uint64_t v)
{
    *(volatile uint64_t *)reg = v;
}

static uint64_t get64(volatile uint32_t *reg)
{
    return *(volatile uint64_t *)reg;
}

static void *table(size_t size, size_t alignment)
{
    uintptr_t pa = alloc_frames((size + PAGE_SIZE - 1) / PAGE_SIZE, alignment / PAGE_SIZE);
    if (!pa)
        return NULL;
    memset(direct(pa), 0, (size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1));
    return direct(pa);
}

// The queue is one page and never holds more than a few commands.
static bool command(uint64_t a, uint64_t b, uint64_t c)
{
    uint64_t *at = commands + write_at / 8;
    at[0] = a;
    at[1] = b;
    at[2] = c;
    at[3] = 0;
    asm volatile("dsb sy" ::: "memory");
    write_at = (write_at + 32) % PAGE_SIZE;
    put64(&ITS(0x88), write_at);
    uint64_t end = monotonic_ns() + 100000000;
    while (ITS(0x90) != write_at)
        if ((ITS(0x90) & 1) || monotonic_ns() > end)
            return false; // stalled or silent
    return true;
}

// The ITS says how large an entry is, and may insist on its page size.
static bool base_register(unsigned i, unsigned devices)
{
    static const unsigned pages[] = {4096, 16384, 65536, 65536};
    volatile uint32_t *reg = &ITS(0x100 + 8 * i);
    uint64_t v = get64(reg);
    unsigned type = v >> 56 & 7, entry = (v >> 48 & 31) + 1;
    if (type != 1 && type != 4)
        return true;
    put64(reg, v & ~(3UL << 8));
    unsigned page = pages[get64(reg) >> 8 & 3];
    size_t size = ((type == 1 ? devices : 16) * entry + page - 1) & ~(size_t)(page - 1);
    void *memory = table(size, page);
    if (!memory)
        return false;
    put64(reg, 1UL << 63 | SHARED | physical(memory) | (uint64_t)(page / 16384 > 1 ? 2 : page / 16384) << 8 |
               (size / page - 1));
    return get64(reg) >> 63;
}

static bool redistributor(void)
{
    uintptr_t base = KBASE + gicv3_boot_redistributor();
    volatile uint32_t *control = (void *)base;
    config = table(16384 - FIRST_LPI, PAGE_SIZE);
    void *pending = table(65536, 65536);
    if (!config || !pending || !(control[2] & 1)) // no physical LPIs
        return false;
    put64(control + 0x70 / 4, physical(config) | 7UL << 7 | 1UL << 10 | 13); // 14 bit numbers
    put64(control + 0x78 / 4, physical(pending) | 7UL << 7 | 1UL << 10 | 1UL << 62);
    asm volatile("dsb sy" ::: "memory");
    control[0] |= 1;
    asm volatile("dsb sy" ::: "memory");
    collector = get64(&ITS(8)) >> 19 & 1 ? base - KBASE : (uint64_t)(control[2] >> 8 & 0xffff) << 16;
    return true;
}

static bool start(void)
{
    unsigned len;
    const char *reg = fdt_find("its@", "reg", &len);
    if (!reg || len < 16)
        return false;
    its = fdt_cells(reg, 2);
    ITS(0) = 0;
    uint64_t end = monotonic_ns() + 100000000;
    while (!(ITS(0) >> 31))
        if (monotonic_ns() > end)
            return false;
    unsigned bits = (get64(&ITS(8)) >> 13 & 31) + 1;
    for (unsigned i = 0; i < 8; i++)
        if (!base_register(i, bits < 12 ? 1u << bits : DEVICES))
            return false;
    if (!redistributor() || !(commands = table(PAGE_SIZE, 65536)))
        return false;
    put64(&ITS(0x80), 1UL << 63 | SHARED | physical(commands));
    put64(&ITS(0x88), 0);
    ITS(0) = 1;
    return command(9, 0, 1UL << 63 | collector) &&  // MAPC: collection 0 is CPU 0
           command(13, 0, 0) && command(5, 0, collector); // INVALL, SYNC
}

unsigned its_msi(unsigned function, uint64_t *address, uint32_t *data)
{
    if (failed || function >= DEVICES || used == LPIS)
        return 0;
    if (!commands && !start()) {
        failed = true;
        return 0;
    }
    unsigned lpi = FIRST_LPI + used;
    uint64_t device = (uint64_t)function << 32;
    // Room for two events of up to 16 bytes, on a 256 byte boundary.
    static unsigned char tables[LPIS][256] __attribute__((aligned(256)));
    config[used] = 0x80 | 3;
    asm volatile("dsb sy" ::: "memory");
    if (!command(8 | device, 0, 1UL << 63 | physical(tables[used])) || // MAPD
        !command(10 | device, (uint64_t)lpi << 32, 0) ||               // MAPTI
        !command(12 | device, 0, 0) || !command(5, 0, collector))         // INV, SYNC
        return 0;
    used++;
    *address = its + 0x10040;
    *data = 0;
    return lpi;
}
