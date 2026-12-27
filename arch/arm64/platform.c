// What QEMU virt and the CPU tell about themselves: ram_detect and boot_command
// read the device tree that QEMU leaves at RAM_BASE, pci_find_host the bridge.
#include <kernel/boot.h>
#include <kernel/driver.h>
#include <kernel/timer.h>
#include <kernel/vdso.h>
#include <kernel/vfs.h>

// Without a usable memory node only the first GiB is assumed.
uintptr_t ram_end = RAM_BASE + (1UL << 30);
size_t ram_size = 1UL << 30;

static void look_for_ram(void)
{
    unsigned len;
    const char *p = fdt_find("memory@", "reg", &len);
    if (!p || len < 16)
        return;
    uint64_t base = fdt_cells(p, 2), bytes = fdt_cells(p + 8, 2);
    if (base != RAM_BASE || !bytes)
        return;
    if (bytes > RAM_LIMIT - RAM_BASE)
        bytes = RAM_LIMIT - RAM_BASE;
    ram_end = RAM_BASE + (bytes & ~(PAGE_SIZE - 1));
    ram_size = ram_end - RAM_BASE;
    mmu_map_ram();
}

void ram_detect(void)
{
    clock_scale(counter_frequency());
    look_for_ram();
    page_setup(0);
}

bool ram_present(uintptr_t pa)
{
    return pa >= RAM_BASE && pa < RAM_END;
}

const char *boot_command(unsigned *len)
{
    return fdt_find("chosen", "bootargs", len);
}

// Each interrupt-map entry holds the function (3 cells), the pin, the GIC and
// its empty address (3 cells), then type, number and flags.
bool pci_find_host(struct pci_host *host)
{
    unsigned len;
    const char *p = fdt_find("pcie@", "reg", &len);
    if (!p || len < 16)
        return false;
    host->config = fdt_cells(p, 2);
    host->buses = fdt_cells(p + 8, 2) >> 20;
    p = fdt_find("pcie@", "ranges", &len);
    for (; p && len >= 28; p += 28, len -= 28)
        if ((fdt_cells(p, 1) >> 24 & 3) == 2 && fdt_cells(p + 4, 2) == fdt_cells(p + 12, 2)) {
            host->memory = fdt_cells(p + 12, 2);
            host->end = host->memory + fdt_cells(p + 20, 2);
        }
    p = fdt_find("pcie@", "interrupt-map", &len);
    for (; p && len >= 40; p += 40, len -= 40)
        host->lines[fdt_cells(p, 1) >> 11 & 3][(fdt_cells(p + 12, 1) - 1) & 3] = fdt_cells(p + 32, 1) + 32;
    return host->config && host->memory;
}

uint32_t pci_port_read(unsigned address)
{
    (void)address;
    return ~0U;
}

void pci_port_write(unsigned address, uint32_t value)
{
    (void)address, (void)value;
}

uint64_t rtc_seconds(void)
{
    return *(volatile uint32_t *)(KBASE + 0x09010000); // PL031
}

void log_cpu(void)
{
    unsigned long midr;
    asm volatile("mrs %0, midr_el1" : "=r"(midr));
    klog(KERN_INFO, "CPU0 arm64 MIDR=0x%lx", midr);
}

void cpu_proc(unsigned i)
{
    emit("processor\t: %u\nmodel name\t: ARM Cortex-A72\nFeatures\t: fp asimd\nCPU "
         "implementer\t: 0x41\nCPU architecture: 8\nCPU part\t: 0xd08\n\n", i);
}

struct panic_state panic_state(const uint64_t *regs)
{
    struct panic_state s;
    (void)regs;
    asm volatile("mrs %0, esr_el1\n mrs %1, far_el1\n mrs %2, elr_el1" : "=r"(s.esr), "=r"(s.far), "=r"(s.elr));
    return s;
}

#define FW_REG(type, off) (*(volatile type *)(KBASE + 0x09020000 + (off)))
void fw_select(unsigned key)
{
    FW_REG(uint16_t, 8) = __builtin_bswap16(key);
}

void fw_read(void *dst, unsigned len)
{
    unsigned char *p = dst;
    while (len--)
        *p++ = FW_REG(uint8_t, 0);
}

void fw_dma(uintptr_t pa)
{
    sync_device();
    FW_REG(uint64_t, 16) = __builtin_bswap64(pa);
}

long arch_call(struct task *t, uint64_t *a)
{
    (void)t;
    log_probe(a[8], NULL, 0);
    return -ENOSYS;
}
