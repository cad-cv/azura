// Interrupt controller interface. arch/arm64/gic.c picks GICv2 or GICv3 from
// the device tree on first use, arch/x86_64/apic.c drives the local APICs. Every other file goes through these calls.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define NO_IRQ 1020 // and up to 1023: nothing to acknowledge
void gic_cpu(void);              // this CPU's interface, its timer PPI and SGIs
uint32_t gic_ack(unsigned *id);  // the token goes back to gic_eoi
void gic_eoi(uint32_t token);
unsigned gic_cpus(void);         // cores the controller serves
void gic_sgi(unsigned cpu);      // SGI 0
void enable_spi(unsigned id);    // level triggered, to CPU 0
unsigned gic_version(void);
// One message signalled interrupt for a PCI function (bus << 8 | devfn), to
// CPU 0. Returns its number and where to write what, or zero.
unsigned gic_msi(unsigned function, uint64_t *address, uint32_t *data);

// arch/arm64/fdt.c: a property of the first node whose name starts like this.
const char *fdt_find(const char *node, const char *property, unsigned *len);
uint64_t fdt_cells(const char *p, unsigned cells);
