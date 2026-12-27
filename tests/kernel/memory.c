// M3 allocator stress and live EL1 translation checks.
// fault_* run in separate guests with panic results checked by run.py.
#include "ktest.h"
#include "machine.h"
#include <kernel/mm.h>
#include <kernel/driver.h>
#include <kernel/vfs.h>

extern char kernel_end[];

void pages(void)
{
    static uint64_t seen[(RAM_LIMIT - RAM_BASE) / PAGE_SIZE / 64];
    uintptr_t first = physical(kernel_end);
    size_t n = (RAM_END - first) / PAGE_SIZE;
    KASSERT_EQ(free_page_count(), n);
    uintptr_t shared = alloc_pages(1);
    KASSERT_EQ(shared, first);
    page_get(shared);
    KASSERT(free_pages(shared, 1));
    KASSERT_EQ(free_page_count(), n - 1);
    KASSERT(free_pages(shared, 1));
    KASSERT_EQ(free_page_count(), n);
    KASSERT_EQ(alloc_pages(0), 0);
    KASSERT_EQ(alloc_pages(SIZE_MAX), 0);
    KASSERT(!free_pages(first - PAGE_SIZE, 1));
    uintptr_t span = alloc_pages(3);
    KASSERT(span);
    KASSERT_EQ(free_page_count(), n - 3);
    KASSERT(!free_pages(span + PAGE_SIZE, 2));
    KASSERT(!free_pages(span, 2));
    KASSERT(!free_pages(span + 1, 3));
    KASSERT(free_pages(span, 3));
    KASSERT(!free_pages(span, 3));
    for (size_t i = 0; i < n; i++) {
        uintptr_t pa = alloc_pages(1);
        KASSERT(pa >= first && pa < RAM_END && !(pa % PAGE_SIZE));
        size_t index = (pa - first) / PAGE_SIZE;
        uint64_t bit = 1UL << (index % 64);
        KASSERT(!(seen[index / 64] & bit));
        seen[index / 64] |= bit;
    }
    KASSERT_EQ(alloc_pages(1), 0);
    for (size_t i = 0; i < n; i += 2)
        KASSERT(free_pages(first + i * PAGE_SIZE, 1));
    KASSERT_EQ(alloc_pages(2), 0);
    for (size_t i = 0; i < n; i += 2) { // in any order, frames freed last come first
        size_t index = (alloc_pages(1) - first) / PAGE_SIZE;
        KASSERT(index < n && index % 2 == 0 && (seen[index / 64] >> (index % 64) & 1));
        seen[index / 64] &= ~(1UL << (index % 64));
    }
    KASSERT_EQ(alloc_pages(1), 0);
    for (size_t i = n; i; i--)
        KASSERT(free_pages(first + (i - 1) * PAGE_SIZE, 1));
    KASSERT_EQ(alloc_pages(n), first);
    KASSERT_EQ(free_page_count(), 0);
    KASSERT(free_pages(first, n));
}

// Runs with 8 GiB. Every 2 MiB block must be mapped to its own memory.
void ram(void)
{
    enum { STEP = 2 << 20 };
    uintptr_t first = (physical(kernel_end) + STEP - 1) & ~(STEP - 1UL);
    KASSERT_EQ(RAM_END, RAM_LIMIT);
    for (uintptr_t pa = first; pa < RAM_END; pa += STEP) {
        if (!ram_present(pa) || !ram_present(pa + STEP - 1))
            continue; // a hole of the PC, with devices or the firmware
        KASSERT_EQ(translate((uintptr_t)direct(pa)), pa);
        *(volatile uintptr_t *)direct(pa) = pa;
        *(volatile uintptr_t *)direct(pa + STEP - 8) = ~pa;
    }
    for (uintptr_t pa = first; pa < RAM_END; pa += STEP) {
        if (!ram_present(pa) || !ram_present(pa + STEP - 1))
            continue; // a hole of the PC, with devices or the firmware
        KASSERT_EQ(*(volatile uintptr_t *)direct(pa), pa);
        KASSERT_EQ(*(volatile uintptr_t *)direct(pa + STEP - 8), ~pa);
    }
    KASSERT(!translate(KBASE + RAM_END));
}

static uint32_t random32(void)
{
    static uint32_t x = 0x9138bc12;
    x ^= x << 13;
    x ^= x >> 17;
    return x ^= x << 5;
}

void heap(void)
{
    enum { SLOTS = 128, STEPS = 12000 };
    struct slot { unsigned char *p; size_t size; unsigned seed; };
    static struct slot slots[SLOTS];
    KASSERT(!kmalloc(0));
    KASSERT(!kmalloc(SIZE_MAX));
    kfree(NULL);
    for (unsigned i = 0; i < STEPS + SLOTS; i++) {
        struct slot *s = &slots[i < STEPS ? random32() % SLOTS : i - STEPS];
        if (s->p) {
            for (size_t j = 0; j < s->size; j++)
                KASSERT_EQ(s->p[j], (unsigned char)(s->seed + j * 37));
            kfree(s->p);
            s->p = NULL;
        } else if (i < STEPS) {
            s->size = 1 + random32() % (i % 5 ? 512 : 16384);
            s->p = kmalloc(s->size);
            KASSERT(s->p && !((uintptr_t)s->p & 15));
            s->seed = random32();
            for (size_t j = 0; j < s->size; j++)
                s->p[j] = s->seed + j * 37;
        }
    }
    size_t n = (RAM_END - physical(kernel_end)) / PAGE_SIZE;
    KASSERT_EQ(alloc_pages(n), physical(kernel_end));
    KASSERT(!kmalloc(1));
    KASSERT(free_pages(physical(kernel_end), n));
}

#ifdef __x86_64__
void mmio(void)
{
    uint64_t cr0, cr3, cr4;
    asm volatile("mov %%cr0, %0\n mov %%cr3, %1\n mov %%cr4, %2" : "=r"(cr0), "=r"(cr3), "=r"(cr4));
    KASSERT_EQ(cr0 & 0xe0010001, 0x80010001); // paging, write protection, caches on
    KASSERT(cr3 && !*(uint64_t *)direct(cr3 & ~4095UL)); // nothing in the lower half
    KASSERT_EQ(cr4 & 0xa0, 0xa0); // PAE and global pages
    KASSERT_EQ(rdmsr(0xc0000080) & 0xd01, 0xd01); // NXE, long mode, SYSCALL
    KASSERT_EQ(rdmsr(0x277) >> 24 & 0xff, 0); // PAT entry 3 is uncached
    KASSERT(!mapped(KERNEL_PA));
    struct pci_host host;
    KASSERT(pci_find_host(&host));
    uintptr_t devices[] = { host.config, host.memory, host.end - PAGE_SIZE };
    for (unsigned i = 0; i < 3; i++) {
        uintptr_t va = KBASE + devices[i];
        KASSERT_EQ(leaf(va) & 0x18, 0x18); // that entry
        KASSERT_EQ(translate(va), devices[i]);
    }
    KASSERT_EQ(leaf(KBASE + physical(kernel_end)) & 0x18, 0);
    KASSERT_EQ(leaf((uintptr_t)mmio) & (2 | 1UL << 63), 0);
    KASSERT_EQ(translate((uintptr_t)mmio), physical(mmio));
    print("UART online\n");
    timer_start();
    while (timer_ticks() < 3)
        cpu_halt();
}
#else
static uint64_t probe(uintptr_t va)
{
    asm volatile("at s1e1r, %0\n isb" :: "r"(va) : "memory");
    return SYS(par_el1);
}

void mmio(void)
{
    KASSERT_EQ(SYS(sctlr_el1) & 0x1005, 0x1005);
    KASSERT_EQ(SYS(mair_el1) & 0xffff, 0xff00);
    KASSERT(SYS(ttbr1_el1) && !SYS(ttbr0_el1));
    KASSERT(SYS(vbar_el1) >= KBASE);
    KASSERT(probe(0x40200000) & 1);
    uintptr_t devices[] = { 0x09000000, 0x08000000, 0x08010000 };
    for (unsigned i = 0; i < 3; i++) {
        uintptr_t va = KBASE + devices[i];
        uint64_t par = probe(va);
        KASSERT_EQ(par & 1, 0);
        KASSERT_EQ(par >> 56, 0);
        KASSERT_EQ(translate(va), devices[i]);
    }
    KASSERT_EQ(probe(KBASE + RAM_BASE) >> 56, 0xff);
    KASSERT_EQ(translate((uintptr_t)mmio), physical(mmio));
    print("UART online\n");
    timer_start();
    while (timer_ticks() < 3)
        cpu_halt();
}
#endif

void mappings(void)
{
    uintptr_t a = alloc_pages(1), b = alloc_pages(1);
    uintptr_t va = MAP_BASE + PAGE_SIZE;
    volatile uint64_t *alias = (void *)va;
    KASSERT(a && b && a != b);
    KASSERT(!map_page(va + 1, a, true));
    KASSERT(!map_page(va, a + 1, true));
    KASSERT(!map_page(KBASE + a, b, true));
    KASSERT(!translate(va));
    KASSERT(map_page(va, a, true));
    KASSERT(!map_page(va, b, true));
    KASSERT_EQ(translate(va + 123), a + 123);
    *alias = 0x1234;
    KASSERT_EQ(*(volatile uint64_t *)direct(a), 0x1234);
    KASSERT(unmap_page(va));
    KASSERT(!unmap_page(va));
    KASSERT(!translate(va));
#ifdef __x86_64__
    KASSERT(!mapped(va));
#else
    KASSERT(probe(va) & 1);
#endif
    *(volatile uint64_t *)direct(b) = 0xabcd;
    KASSERT(map_page(va, b, false));
    KASSERT_EQ(translate(va), b);
    KASSERT_EQ(*alias, 0xabcd);
    KASSERT(unmap_page(va));
    KASSERT(free_pages(a, 1) && free_pages(b, 1));
}

static volatile uint32_t *fault_target(bool writable)
{
    uintptr_t pa = alloc_pages(1);
    KASSERT(pa);
    *(volatile uint32_t *)direct(pa) = RETURN_CODE; // RET if execution slips through
    KASSERT(map_page(MAP_BASE, pa, writable));
    volatile uint32_t *target = (void *)MAP_BASE;
#ifdef __x86_64__
    KASSERT_EQ(*target, 0xc3c3c3c3);
#else
    KASSERT_EQ(*target, 0xd65f03c0);
#endif
    return target;
}

void fault_ro(void)
{
    *fault_target(false) = 0;
    KASSERT(0);
}

void fault_nx(void)
{
    volatile uint32_t *target = fault_target(true);
    code_sync(target);
    ((void (*)(void))target)();
    KASSERT(0);
}

void fault_unmapped(void)
{
    volatile uint32_t *target = fault_target(true);
    KASSERT(unmap_page(MAP_BASE));
    (void)*target;
    KASSERT(0);
}

// Every pair of alignments and short length, then overlapping moves.
void *memmove(void *, const void *, size_t);
void copies(void)
{
    static unsigned char from[256], to[256], want[256];
    for (unsigned i = 0; i < sizeof from; i++)
        from[i] = i * 7 + 1;
    for (unsigned s = 0; s < 9; s++)
        for (unsigned d = 0; d < 9; d++)
            for (unsigned n = 0; n < 200; n++) {
                memset(to, 0xa5, sizeof to);
                KASSERT(memcpy(to + 16 + d, from + s, n) == to + 16 + d);
                for (unsigned i = 0; i < sizeof to; i++)
                    KASSERT_EQ(to[i], i - 16 - d < n ? from[i - 16 - d + s] : 0xa5);
            }
    for (unsigned s = 0; s < 40; s++)
        for (unsigned d = 0; d < 40; d++)
            for (unsigned n = 0; n < 200; n += 13) {
                for (unsigned i = 0; i < sizeof to; i++)
                    want[i] = to[i] = from[i];
                for (unsigned i = 0; i < n; i++)
                    want[d + i] = from[s + i];
                memmove(to + d, to + s, n);
                KASSERT(!memcmp(to, want, sizeof to));
            }
}
