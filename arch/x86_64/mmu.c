// mmu_enable builds the direct map from the memory map of the firmware while it
// still runs on the identity map. Every CPU has its own top table, whose first
// entry is the user's: tlb_flush_user puts it there and user_cr3 attaches it.
#include <kernel/smp.h>
#include <kernel/mm.h>
#include <arch/pte.h>
#include "boot.h"

#define BLOCK (512 * PAGE_SIZE)
#define GIB (1UL << 30)
#define KEEP (1UL << 63) // in CR3: leave translations of this PCID alone
#define DATA (PRESENT | WRITABLE | AF | DIRTY | GLOBAL | NX)

typedef uint64_t Table[512] __attribute__((aligned(4096)));
#define POOL 208 // 64 TiB of RAM take 128, the edges of its ranges the rest
static Table boot_top, boot_low, kernel_top, user_top, image[2], window[2], leaves, pool[POOL];
static unsigned pooled;
static uintptr_t base; // where tables are reached, zero on the identity map
static bool tagged, targeted; // PCID and INVPCID

static uint64_t *table_at(uint64_t entry)
{
    return (uint64_t *)(base + (entry & ADDR));
}

static uintptr_t table_new(void)
{
    if (pooled < POOL)
        return physical(pool[pooled++]);
    uintptr_t pa = base ? alloc_pages(1) : 0;
    if (pa)
        page_zero(direct(pa));
    return pa;
}

// A new entry of the top table, which every CPU has a copy of.
static void spread(unsigned i)
{
    boot_top[i] = kernel_top[i];
    for (unsigned n = 0; base && n < MAX_CPUS; n++)
        if (cpus[n].arch.top)
            cpus[n].arch.top[i] = kernel_top[i];
}

// The entry for pa in the direct map, of 1 GiB (30) or 2 MiB (21), or the
// larger leaf that covers it. NULL without memory for the tables above it.
static uint64_t *entry_of(uintptr_t pa, int level)
{
    uintptr_t va = KBASE + pa;
    uint64_t *table = kernel_top;
    for (int shift = 39;; shift -= 9) {
        uint64_t *slot = &table[va >> shift & 511];
        if (shift == level || is_block(*slot))
            return slot;
        if (!*slot) {
            uintptr_t next = table_new();
            if (!next)
                return NULL;
            *slot = next | PRESENT | WRITABLE;
            if (shift == 39)
                spread(va >> shift & 511);
        }
        table = table_at(*slot);
    }
}

// What is mapped already stays as it is.
static void map_range(uintptr_t pa, uintptr_t end, uint64_t flags)
{
    for (pa &= ~(BLOCK - 1); pa < end;) {
        bool large = !(pa % GIB) && end - pa >= GIB;
        uint64_t *slot = entry_of(pa, large ? 30 : 21);
        if (large && slot && *slot && !is_block(*slot)) {
            large = false; // in parts
            slot = entry_of(pa, 21);
        }
        if (!slot && !base) { // out of tables, better too much than too little
            slot = entry_of(pa &= ~(GIB - 1), 30);
            large = true;
        }
        if (slot && !*slot)
            *slot = pa | flags | BLOCK_LEAF;
        pa += large ? GIB : BLOCK;
    }
}

// References are relative to the program counter, so they are physical here.
void mmu_enable(void)
{
    extern char ro_start[], rw_start[];
    const struct boot_info *info = (const struct boot_info *)BOOT_INFO_PA;
    for (unsigned i = 0; i < 1024; i++) {
        uintptr_t pa = KERNEL_PA + i * PAGE_SIZE;
        image[i / 512][i % 512] = pa | PRESENT | AF | DIRTY | GLOBAL |
            (pa < physical(ro_start) ? 0 : pa < physical(rw_start) ? NX : NX | WRITABLE);
    }
    for (unsigned i = 0; i < 2; i++)
        *entry_of(KERNEL_PA + i * BLOCK, 21) = physical(image[i]) | PRESENT | WRITABLE;
    for (unsigned i = 0; i < info->ranges; i++) {
        const struct memory_range *r = &info->range[i];
        if (!r->type || r->type == 11 || r->type == 12 || r->base >= RAM_MOST)
            continue; // reserved or devices
        uintptr_t end = r->base + r->size;
        map_range(r->base, end < RAM_MOST ? end : RAM_MOST, DATA);
    }
    kernel_top[MAP_BASE >> 39 & 511] = physical(window[0]) | PRESENT | WRITABLE;
    window[0][0] = physical(window[1]) | PRESENT | WRITABLE;
    window[1][0] = physical(leaves) | PRESENT | WRITABLE;
    spread(MAP_BASE >> 39 & 511);
    boot_top[0] = physical(boot_low) | PRESENT | WRITABLE;
    boot_low[0] = PRESENT | WRITABLE | BLOCK_LEAF; // executable, for this function and trampoline.S
    wrmsr(0xc0000080, rdmsr(0xc0000080) | 1 << 11 | 1); // NXE and SCE
    uint64_t cr0, cr4;
    asm volatile("mov %%cr4, %0" : "=r"(cr4));
    asm volatile("mov %0, %%cr4" :: "r"(cr4 & ~(1UL << 7 | 1UL << 17)));
    asm volatile("mov %0, %%cr3" :: "r"(physical(boot_top)) : "memory");
    asm volatile("mov %0, %%cr4" :: "r"((cr4 | 1UL << 7) & ~(1UL << 17))); // global pages
    asm volatile("mov %%cr0, %0" : "=r"(cr0));
    asm volatile("mov %0, %%cr0" :: "r"(cr0 | 1UL << 16) : "memory"); // WP
}

// The top table of a CPU that is about to start.
bool mmu_prepare(struct cpu *c)
{
    uintptr_t pa = alloc_pages(1);
    if (!pa)
        return false;
    c->arch.top = direct(pa);
    page_copy(c->arch.top, kernel_top);
    return true;
}

uintptr_t mmu_boot_table(void)
{
    return physical(boot_top);
}

// Also the place for the features that need the final table.
void mmu_detach(void)
{
    struct cpu *c = this_cpu();
    struct cpuid one = cpuid(1, 0), seven = cpuid(7, 0);
    if (c == cpus) {
        base = KBASE;
        for (unsigned i = 256; i < 512; i++)
            user_top[i] = kernel_top[i];
        c->arch.top = user_top;
    }
    wrmsr(0x277, (rdmsr(0x277) & ~(0xffUL << 32)) | 1UL << 32); // PAT entry 4 combines writes
    asm volatile("mov %0, %%cr3" :: "r"(physical(kernel_top)) : "memory");
    uint64_t cr4;
    asm volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 &= ~(1UL << 7);
    asm volatile("mov %0, %%cr4" :: "r"(cr4)); // drops global entries too
    cr4 |=
        1UL << 7 | (one.c >> 17 & 1) << 17 | (uint64_t)(seven.b >> 7 & 1) << 20 | (uint64_t)(seven.b >> 20 & 1) << 21;
    asm volatile("mov %0, %%cr4" :: "r"(cr4)); // PGE, PCIDE, SMEP, SMAP
    tagged = one.c >> 17 & 1;
    targeted = seven.b >> 10 & 1;
    c->arch.kernel_cr3 = physical(kernel_top) | (tagged ? KEEP : 0);
    c->arch.flush = true;
}

// User entries carry PCID 1 and kernel entries are global.
uint64_t user_cr3(void)
{
    struct cpu *c = this_cpu();
    uint64_t v = physical(c->arch.top) | (tagged ? 1 | (c->arch.flush ? 0 : KEEP) : 0);
    c->arch.flush = false;
    return v;
}

void tlb_flush_user(uintptr_t user)
{
    struct cpu *c = this_cpu();
    c->arch.top[0] = user ? user | TABLE : 0;
    c->arch.flush = true;
}

void tlb_flush_pages(uintptr_t start, uintptr_t end)
{
    if (!tagged)
        return; // the detour through kernel_top has dropped everything
    if (!targeted) {
        this_cpu()->arch.flush = true;
        return;
    }
    for (uintptr_t va = start; va < end; va += PAGE_SIZE) {
        struct { uint64_t pcid, va; } what = {1, va};
        asm volatile("invpcid %0, %1" :: "m"(what), "r"(0UL) : "memory");
    }
}

// Registers of devices, in blocks of 2 MiB or 1 GiB.
void map_device(uintptr_t pa, size_t size)
{
    map_range(pa, pa + size, DATA | UNCACHED);
    sync_cpus();
}

// Device memory that takes long writes. It must fill its blocks, since other
// registers in them would not stand this. False if it stays unmapped.
bool map_combining(uintptr_t pa, size_t size)
{
    if (pa % BLOCK || size % BLOCK)
        return false;
    map_range(pa, pa + size, DATA | COMBINING);
    sync_cpus();
    return true;
}

void framebuffer_nc(uintptr_t pa)
{
    (void)pa; // the host sees through the caches
}

uintptr_t translate(uintptr_t va)
{
    if (va < KBASE)
        return 0;
    const uint64_t *table = kernel_top;
    for (int shift = 39; shift >= 12; shift -= 9) {
        uint64_t entry = table[(va >> shift) & 511];
        if (!(entry & PRESENT))
            return 0;
        if (shift == 12 || is_block(entry))
            return (entry & ADDR) | (va & ((1UL << shift) - 1));
        table = direct(entry & ADDR);
    }
    return 0;
}

// Only the calling CPU uses the window.
static bool change(uintptr_t va, uint64_t entry)
{
    uintptr_t offset = va - MAP_BASE;
    if (offset >= BLOCK || offset % PAGE_SIZE)
        return false;
    uint64_t *slot = &leaves[offset / PAGE_SIZE];
    if (!!*slot == !!entry)
        return false;
    *slot = entry;
    asm volatile("invlpg (%0)" :: "r"(va) : "memory");
    return true;
}

bool map_page(uintptr_t va, uintptr_t pa, bool writable)
{
    extern char kernel_end[];
    if (pa < physical(kernel_end) || pa >= RAM_END || pa % PAGE_SIZE)
        return false;
    return change(va, pa | (DATA & ~(writable ? 0 : WRITABLE)));
}

bool unmap_page(uintptr_t va)
{
    return change(va, 0);
}

// Instruction fetches see every store, on all CPUs that serialize, which a
// return to user space does.
void clean_code(uintptr_t pa)
{
    (void)pa;
}

void publish_code(void)
{
}
