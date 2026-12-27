// Between gic.c (choice and GICv2), gicv3.c and gic_its.c.
#pragma once
#include <kernel/irq.h>
#include <kernel/mm.h>

#define TIMER_IRQ 30
#define GICD(offset) (*(volatile uint32_t *)(KBASE + 0x08000000UL + (offset)))
void gicv3_init(uintptr_t redistributors, unsigned long size);
void gicv3_cpu(void);
uint32_t gicv3_ack(void);
void gicv3_eoi(uint32_t token);
unsigned gicv3_cpus(void);
void gicv3_sgi(unsigned cpu);
void gicv3_route(unsigned id);
// Physical address of CPU 0's redistributor, for the LPI tables.
uintptr_t gicv3_boot_redistributor(void);
unsigned its_msi(unsigned function, uint64_t *address, uint32_t *data);
