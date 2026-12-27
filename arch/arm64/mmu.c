// mmu_enable builds the virt direct map while still executing physically.
// mmu_map_ram adds the RAM above the first GiB once its size is known.
#include <kernel/mm.h>
#include <arch/pte.h>

#define BLOCK (512 * PAGE_SIZE)
#define GIB (1UL << 30)
#define VALID 1UL
#define RAM (AF | INNER | NORMAL | UXN)
#define DEVICE (AF | PXN | UXN | (2UL << 8))

typedef uint64_t Table[512] __attribute__((aligned(4096)));
static Table root, devices, ram, image, window, leaves;

// PC-relative references use the load address until the high branch.
void mmu_join(void)
{
    // Both halves use 39-bit VAs, 4 KiB granules, inner-shareable WBWA
    // walks and 40-bit output addresses. Attr0 nGnRnE, Attr1 normal WBWA.
    uint64_t tcr = 25 | (3UL << 12) | (5UL << 8);
    tcr |= (tcr << 16) | (2UL << 30) | (2UL << 32);
    uintptr_t base = physical(root);
    uint64_t control;
    asm volatile("mrs %0, sctlr_el1" : "=r"(control));
    control |= 1 | (1 << 2) | (1 << 12); // M, C, I
    control |= (1 << 15) | (1 << 26); // UCT, UCI for EL0 __clear_cache
    asm volatile("dsb sy\n msr mair_el1, %0\n msr tcr_el1, %1\n"
                 "msr ttbr0_el1, %2\n msr ttbr1_el1, %2\n isb\n"
                 "tlbi vmalle1\n ic iallu\n dsb sy\n isb\n"
                 "msr sctlr_el1, %3\n isb"
                 :: "r"(0x44ff00UL), "r"(tcr), "r"(base), "r"(control) : "memory");
}

void mmu_enable(void)
{
    extern char ro_start[], rw_start[];
    root[0] = physical(devices) | TABLE;
    devices[0x08000000 / BLOCK] = 0x08000000 | DEVICE | VALID;
    devices[0x09000000 / BLOCK] = 0x09000000 | DEVICE | VALID;
    devices[0x0a000000 / BLOCK] = 0x0a000000 | DEVICE | VALID;
    root[1] = physical(ram) | TABLE;
    for (unsigned i = 0; i < 512; i++) {
        ram[i] = (RAM_BASE + i * BLOCK) | RAM | PXN | VALID;
        uintptr_t pa = RAM_BASE + BLOCK + i * PAGE_SIZE;
        uint64_t attrs = pa < physical(ro_start) ? RO :
                         pa < physical(rw_start) ? RO | PXN : PXN;
        image[i] = pa | RAM | attrs | TABLE;
    }
    ram[1] = physical(image) | TABLE;
    root[(MAP_BASE >> 30) & 511] = physical(window) | TABLE;
    window[0] = physical(leaves) | TABLE;
    mmu_join();
}

// The first GiB is mapped by mmu_enable. Runs before other CPUs start.
void mmu_map_ram(void)
{
    for (uintptr_t pa = RAM_BASE + GIB; pa < RAM_END; pa += GIB)
        root[pa / GIB] = pa | RAM | PXN | VALID;
    asm volatile("dsb ishst\n isb" ::: "memory");
}

// Called once at boot on fresh, block-aligned RAM. The final MiB of
// the second block remains ordinary WB memory. Attr2 is normal NC.
void framebuffer_nc(uintptr_t pa)
{
    static Table last;
    unsigned i = (pa - RAM_BASE) / BLOCK;
    for (unsigned j = 0; j < 512; j++)
        last[j] = (pa + BLOCK + j * PAGE_SIZE) | AF | INNER | UXN | PXN | TABLE |
                  (j < 256 ? NC : NORMAL);
    ram[i] = ram[i+1] = 0;
    asm volatile("dsb ishst\n tlbi vmalle1\n dsb ish\n isb" ::: "memory");
    ram[i] = pa | AF | INNER | UXN | PXN | VALID | NC;
    ram[i+1] = physical(last) | TABLE;
    asm volatile("dsb ishst\n isb" ::: "memory");
}

// Device windows found at boot, before other CPUs start. Below 1 GiB in 2 MiB
// blocks, above RAM in 1 GiB blocks.
void map_device(uintptr_t pa, size_t size)
{
    for (uintptr_t end = pa + size; pa < end;) {
        if (pa < GIB) {
            devices[pa / BLOCK] = (pa & ~(BLOCK - 1)) | DEVICE | VALID;
            pa = (pa & ~(BLOCK - 1)) + BLOCK;
        } else {
            if (pa / GIB < 512 && !root[pa / GIB])
                root[pa / GIB] = (pa & ~(GIB - 1)) | DEVICE | VALID;
            pa = (pa & ~(GIB - 1)) + GIB;
        }
    }
    asm volatile("dsb ishst\n isb" ::: "memory");
}

bool map_combining(uintptr_t pa, size_t size)
{
    (void)pa, (void)size;
    return false;
}

uintptr_t translate(uintptr_t va)
{
    if (va < KBASE)
        return 0;
    const uint64_t *table = root;
    for (int shift = 30; shift >= 12; shift -= 9) {
        uint64_t entry = table[(va >> shift) & 511];
        if (!(entry & VALID))
            return 0;
        if (shift == 12 || (entry & TABLE) == VALID)
            return (entry & ADDR) | (va & ((1UL << shift) - 1));
        table = direct(entry & ADDR);
    }
    return 0;
}

static bool change(uintptr_t va, uint64_t entry)
{
    uintptr_t offset = va - MAP_BASE;
    if (offset >= BLOCK || offset % PAGE_SIZE)
        return false;
    uint64_t *slot = &leaves[offset / PAGE_SIZE];
    if (!!*slot == !!entry)
        return false; // break before make
    *slot = entry;
    asm volatile("dsb ishst\n tlbi vaae1is, %0\n dsb ish\n isb"
                 :: "r"((va >> 12) & ((1UL << 44) - 1)) : "memory");
    return true;
}

bool map_page(uintptr_t va, uintptr_t pa, bool writable)
{
    extern char kernel_end[];
    if (pa < physical(kernel_end) || pa >= RAM_END || pa % PAGE_SIZE)
        return false;
    return change(va, pa | RAM | TABLE | PXN | (writable ? 0 : RO));
}

bool unmap_page(uintptr_t va)
{
    return change(va, 0);
}

// A space owns its entire three-level tree, including the leaf frames.

// Clean each direct alias to the point of unification, then invalidate
// every instruction cache once for the entire executable range.
void clean_code(uintptr_t pa)
{
    for (uintptr_t i = 0; i < PAGE_SIZE; i += 32)
        asm volatile("dc cvau, %0" :: "r"(direct(pa+i)) : "memory");
    // Another CPU may rely on this clean and only publish.
    asm volatile("dsb ish" ::: "memory");
}

void publish_code(void)
{
    asm volatile("dsb ish\n ic ialluis\n dsb ish\n isb" ::: "memory");
}
