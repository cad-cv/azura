// The PC around the CPU: ram_detect reads the memory map of the loader,
// pci_find_host the ACPI tables, fw_cfg sits on ports.
#include <kernel/boot.h>
#include <kernel/driver.h>
#include <kernel/timer.h>
#include <kernel/smp.h>
#include <kernel/vfs.h>
#include "boot.h"

#define GIB (1UL << 30)
#define BLOCK (2UL << 20)
#define LEAST (16UL << 20) // smaller usable regions are not worth their holes
extern char kernel_end[];
uintptr_t ram_end;
size_t ram_size;

// The next region of usable memory from *at on, over types that touch.
static bool usable(unsigned *i, uintptr_t *start, uintptr_t *end)
{
    const struct boot_info *info = boot_info_page;
    while (*i < info->ranges && !range_usable(&info->range[*i]))
        ++*i;
    if (*i == info->ranges)
        return false;
    *start = *end = info->range[*i].base;
    for (; *i < info->ranges && range_usable(&info->range[*i]) && info->range[*i].base == *end; ++*i)
        *end += info->range[*i].size;
    if (*end > RAM_MOST)
        *end = RAM_MOST;
    return true;
}

// Tables for more RAM than RAM_LIMIT go to the end of the last region with
// room for them.
void ram_detect(void)
{
    uintptr_t start, end, last = 0, tables = 0, room = 0;
    clock_setup();
    if (boot_info_page->magic != BOOT_MAGIC)
        panic("no boot information");
    for (unsigned i = 0; usable(&i, &start, &end);)
        if (start < end && end - start >= LEAST)
            ram_end = end & ~(PAGE_SIZE - 1);
    if (ram_end > RAM_LIMIT) {
        room = (page_tables(ram_end / PAGE_SIZE) + BLOCK - 1) & ~(BLOCK - 1);
        for (unsigned i = 0; usable(&i, &start, &end);)
            if (start < end && end - start >= room + LEAST && end - room > physical(kernel_end) + LEAST)
                tables = (end & ~(PAGE_SIZE - 1)) - room;
        if (!tables)
            panic("no room for the page tables of the allocator");
        if (tables + room == ram_end)
            ram_end = tables;
    }
    page_setup(tables);
    ram_size = 0;
    for (unsigned i = 0; usable(&i, &start, &end);) {
        if (start >= end || end - start < LEAST)
            continue;
        if (last)
            page_hole(last, start);
        ram_size += end - start;
        last = end;
    }
    ram_size -= room;
    if (tables && tables < ram_end)
        page_hole(tables, tables + room);
}

bool ram_present(uintptr_t pa)
{
    uintptr_t start, end;
    for (unsigned i = 0; usable(&i, &start, &end);)
        if (pa >= start && pa < end && pa < ram_end)
            return end - start >= LEAST;
    return false;
}

// A page below 1 MiB, where a CPU can start.
uintptr_t low_page(void)
{
    uintptr_t start, end;
    for (unsigned i = 0; usable(&i, &start, &end);) {
        start = start < PAGE_SIZE ? PAGE_SIZE : (start + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
        if (start + PAGE_SIZE <= end && start < 0xa0000)
            return start;
    }
    return 0;
}

const char *boot_command(unsigned *len)
{
    *len = boot_info_page->command_length;
    return boot_info_page->command;
}

uint32_t pci_port_read(unsigned address)
{
    outl(0xcf8, address);
    return inl(0xcfc);
}

void pci_port_write(unsigned address, uint32_t value)
{
    outl(0xcf8, address);
    outl(0xcfc, value);
}

// UEFI has set up all devices. Whatever it left out can go to the 32-bit
// window that q35 has between RAM and the configuration space.
bool pci_find_host(struct pci_host *host)
{
    const struct machine *m = machine();
    host->assigned = true;
    host->nspaces = 0;
    for (unsigned i = 0; i < m->nspaces && host->nspaces < PCI_SPACES; i++)
        if (m->space[i].segment < 16)
            host->space[host->nspaces++] =
                (struct pci_space){m->space[i].base, m->space[i].segment << 8 | m->space[i].first,
                                   m->space[i].segment << 8 | m->space[i].last};
    host->config = host->memory = host->end = 0;
    if (!m->ecam || m->space[0].first || m->space[0].segment) {
        for (unsigned i = 0; i < 16; i++)
            host->lines[i / 4][i % 4] = 0;
        return true;
    }
    map_device(m->ecam, (uintptr_t)m->buses << 20);
    uintptr_t low = 0, start, end;
    for (unsigned i = 0; usable(&i, &start, &end);)
        if (end <= 4 * GIB)
            low = end;
    // The table for this is AML code. QEMU's Q35 host bridge has it fixed for
    // slots 0 to 24, other machines need functions that send messages.
    bool known = *(volatile uint32_t *)direct(m->ecam) == 0x29c08086;
    for (unsigned i = 0; i < 16; i++)
        host->lines[i / 4][i % 4] = known ? LINE_VECTOR + (i / 4 + i % 4) % 4 : 0;
    host->config = m->ecam;
    host->buses = m->buses;
    host->memory = low <= 3 * GIB ? 3 * GIB : 0;
    host->end = m->ecam > 3 * GIB && m->ecam < 4 * GIB ? m->ecam : 0xfec00000;
    if (known)
        map_device(host->memory, host->end - host->memory);
    return true;
}

void log_cpu(void)
{
    struct { struct cpuid part[3]; char end; } name = {0};
    for (unsigned i = 0; i < 3; i++)
        name.part[i] = cpuid(0x80000002 + i, 0);
    struct cpuid id = cpuid(1, 0);
    klog(KERN_INFO, "CPU0 x86_64 signature=0x%x %s", id.a, (const char *)&name);
}

static void flags(const char *const *names, uint32_t bits)
{
    for (; *names; names++, bits >>= 1)
        if ((bits & 1) && **names)
            emit(" %s", *names);
}

// Only what a program can use, so no AVX-512.
void cpu_proc(unsigned i)
{
    static const char *const basic[] = {"fpu", "", "", "", "tsc", "", "", "", "cx8", "", "", "", "", "", "", "cmov",
        "", "", "", "clflush", "", "", "", "mmx", "fxsr", "sse", "sse2", NULL};
    static const char *const more[] = {"pni", "pclmulqdq", "",      "",       "",       "",     "",       "",
                                       "",    "ssse3",     "",      "",       "fma",    "cx16", "",       "",
                                       "",    "",          "",      "sse4_1", "sse4_2", "",     "movbe",  "popcnt",
                                       "",    "aes",       "xsave", "",       "avx",    "f16c", "rdrand", NULL};
    static const char *const seven[] = {"fsgsbase", "", "", "bmi1", "", "avx2", "", "", "bmi2", "erms", NULL};
    static const char *const wide[] = {"", "", "", "", "", "", "", "", "gfni", "vaes", "vpclmulqdq", NULL};
    struct { struct cpuid part[3]; char end; } name = {0};
    struct cpuid zero = cpuid(0, 0), one = cpuid(1, 0);
    uint32_t vendor[4] = {zero.b, zero.d, zero.c, 0};
    for (unsigned n = 0; n < 3; n++)
        name.part[n] = cpuid(0x80000002 + n, 0);
    unsigned family = one.a >> 8 & 15, model = one.a >> 4 & 15;
    if (family == 6 || family == 15)
        model |= one.a >> 12 & 0xf0;
    if (family == 15)
        family += one.a >> 20 & 255;
    emit("processor\t: %u\nvendor_id\t: %s\ncpu family\t: %u\nmodel\t\t: %u\nmodel name\t: %s\nstepping\t: %u\n"
         "cpu MHz\t\t: %u.000\nflags\t\t:", i, (const char *)vendor, family, model, (const char *)&name, one.a & 15,
         (unsigned)(tsc_frequency / 1000000));
    flags(basic, one.d);
    struct cpuid ext = cpuid(7, 0);
    // FMA, AVX and F16C, AVX2, the wide AES and carry-less multiplication
    flags(more, cpu_avx ? one.c : one.c & ~(1u << 12 | 1u << 28 | 1u << 29));
    flags(seven, cpu_avx ? ext.b : ext.b & ~(1u << 5));
    flags(wide, cpu_avx ? ext.c : ext.c & ~(3u << 9));
    emit(" syscall nx lm\nclflush size\t: %u\ncache_alignment\t: 64\n\n", (one.b >> 8 & 255) * 8);
}

void fw_select(unsigned key)
{
    outw(0x510, key);
}

void fw_read(void *dst, unsigned len)
{
    unsigned char *p = dst;
    while (len--)
        *p++ = inb(0x511);
}

void fw_dma(uintptr_t pa)
{
    sync_device();
    outl(0x514, __builtin_bswap32(pa >> 32));
    outl(0x518, __builtin_bswap32(pa));
}

_Noreturn void shutdown(unsigned status)
{
#ifdef CONFIG_KTEST
    // The last line of the serial output carries the status for tests/run.py.
    print(status ? "\n[exit] 1\n" : "\n[exit] 0\n");
#else
    (void)status;
#endif
    system_power(0);
}

_Noreturn void system_power(int reset)
{
    while (!(inb(0x3fd) & 64)) // let the UART finish
        ;
    const struct machine *m = machine();
    if (reset) {
        if (m->reset_kind == 1)
            outb(m->reset, m->reset_value);
        else if (!m->reset_kind && translate((uintptr_t)direct(m->reset)))
            *(volatile uint8_t *)direct(m->reset) = m->reset_value;
        outb(0xcf9, 2);
        outb(0xcf9, 6);
        outb(0x64, 0xfe); // the keyboard controller
        struct { uint16_t limit; uint64_t base; } __attribute__((packed)) none = {0, 0};
        asm volatile("lidt %0\n int3" :: "m"(none));
    } else {
        if (m->pm1a)
            outw(m->pm1a, m->sleep);
        if (m->pm1b)
            outw(m->pm1b, m->sleep_b);
    }
    for (;;)
        asm volatile("cli\n hlt");
}
