// What efi/loader.c leaves at BOOT_INFO_PA, and what the files of this
// directory offer each other.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <arch/layout.h>

#define BOOT_MAGIC 0x415a5552414f4f54UL
struct memory_range { uint64_t base, size; uint32_t type, pad; }; // UEFI type
struct boot_info {
    uint64_t magic, rsdp;
    uint32_t ranges, command_length;
    char command[2048];
    struct memory_range range[1024]; // sorted, neighbours of a type merged
};
_Static_assert(sizeof(struct boot_info) <= 0x10000, "fits before the kernel");
#define boot_info_page ((const struct boot_info *)(KBASE + BOOT_INFO_PA))
// Free once the firmware is gone: loader and boot services, conventional.
static inline bool range_usable(const struct memory_range *r)
{
    return (r->type >= 1 && r->type <= 4) || r->type == 7;
}

struct cpu;
bool mmu_prepare(struct cpu *);
void cpu_setup(struct cpu *); // GDT, IDT, TSS and the registers of this CPU
void mmu_detach(void);        // drop the identity map
uintptr_t mmu_boot_table(void); // for trampoline.S
void clock_setup(void);
void apic_setup(void);
uintptr_t low_page(void); // platform.c
bool irq_noted(void);
bool intc_note(unsigned vector); // from entry.S, true if that was all
#define TIMER_VECTOR 0x30
#define UART_VECTOR 0x31
#define POWER_VECTOR 0x32 // the SCI of ACPI
#define LINE_VECTOR 0x38 // PCI INTx on GSI 20 to 23
#define LINE_GSI 20
#define MSI_VECTOR 0x40 // and up, below KICK_VECTOR
#define KICK_VECTOR 0xf0
#define SPURIOUS_VECTOR 0xff

// acpi.c
#define SPACES 32
struct machine {
    uintptr_t apic, ioapic, ecam; // ecam and buses are the first of the spaces
    unsigned ioapic_base, uart_gsi, buses;
    unsigned nspaces;
    struct { uintptr_t base; uint16_t segment; uint8_t first, last; } space[SPACES];
    // Registers for power: ports, zero if missing. sleep is what turns it off.
    uint16_t pm1a, pm1b, event, event_length, smi;
    uint8_t acpi_on;
    uint32_t sleep, sleep_b;
    uint8_t reset_kind, reset_value; // 0 for memory, 1 for a port, 255 for neither
    uintptr_t reset;
    unsigned sci_gsi;
    bool sci_low, sci_edge, button; // the button needs no AML code
    unsigned cpus;
    uint32_t ids[1024]; // of the local APICs, in the order of the table
};
const struct machine *machine(void);
void button_enable(void);
void button_irq(void);
