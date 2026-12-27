// Barriers, interrupt masking, the counter and TLB maintenance of arm64.
// Every architecture offers the same names, generic code uses nothing else.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct arch_cpu {}; // nothing to add to struct cpu
#define VIRTIO_MMIO_SLOTS 32
#define VIRTIO_MMIO_BASE 0x0a000000UL

static inline void *cpu_self(void)
{
    void *c;
    asm volatile("mrs %0, tpidr_el1" : "=r"(c));
    return c;
}

static inline void sync_device(void) { asm volatile("dsb sy" ::: "memory"); }
static inline void sync_dma(void) { asm volatile("dmb sy" ::: "memory"); }
static inline void sync_cpus(void) { asm volatile("dmb ish" ::: "memory"); }
static inline void sync_loads(void) { asm volatile("dmb ishld" ::: "memory"); }
// Contents before the pointer to them, also for the page table walker.
static inline void sync_stores(void) { asm volatile("dmb ishst" ::: "memory"); }

static inline void irq_enable(void) { asm volatile("msr daifclr, #2" ::: "memory"); }
static inline void irq_disable(void) { asm volatile("msr daifset, #2" ::: "memory"); }
static inline void irq_disable_all(void) { asm volatile("msr daifset, #0xf"); }
static inline uint64_t irq_save(void)
{
    uint64_t flags;
    asm volatile("mrs %0, daif\n msr daifset, #2" : "=r"(flags) :: "memory");
    return flags;
}
static inline void irq_restore(uint64_t flags) { asm volatile("msr daif, %0" :: "r"(flags) : "memory"); }

// Spinning: cpu_pause may sleep until cpu_wake of another CPU.
static inline void cpu_pause(void) { asm volatile("wfe"); }
static inline void cpu_wake(void) { asm volatile("dsb ishst\n sev" ::: "memory"); }
static inline void cpu_relax(void) { asm volatile("yield"); }
static inline void cpu_halt(void) { asm volatile("wfi"); }
// With interrupts masked: sleep until one is pending, and look for one.
// intc_ack then takes it.
static inline void irq_wait(void) { asm volatile("dsb sy; wfi" ::: "memory"); }
// The GIC tells what came only together with the acknowledgement.
static inline bool irq_kicked(void) { return false; }
static inline bool irq_waiting(void)
{
    uint64_t irq;
    asm volatile("yield\n mrs %0, isr_el1" : "=r"(irq));
    return irq;
}
static inline void kick_prepare(void) { asm volatile("dsb ishst" ::: "memory"); }

// Enter exception_dispatch with kind 2.
static inline void scheduler_trap(void) { asm volatile("svc #1" ::: "memory"); }

static inline uint64_t counter_read(void)
{
    uint64_t now;
    asm volatile("isb\n mrs %0, cntpct_el0" : "=r"(now));
    return now;
}
static inline uint64_t counter_frequency(void)
{
    uint64_t frequency;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    return frequency;
}
// Interrupt this CPU once the counter reaches at, at once if it has.
static inline void timer_program(uint64_t at)
{
    asm volatile("msr cntp_cval_el0, %0\n isb" :: "r"(at) : "memory");
}

// Translations of user space on this CPU. User tables are detached meanwhile.
static inline void tlb_flush_user(uintptr_t root)
{
    (void)root;
    asm volatile("dsb ishst\n tlbi vmalle1\n dsb ish\n isb" ::: "memory");
}
static inline void tlb_flush_pages(uintptr_t start, uintptr_t end)
{
    asm volatile("dsb ishst" ::: "memory");
    for (uintptr_t va = start; va < end; va += 4096)
        asm volatile("tlbi vaae1, %0" :: "r"(va >> 12) : "memory");
    asm volatile("dsb ish\n isb" ::: "memory");
}
static inline void user_attach(uintptr_t root)
{
    asm volatile("dsb ishst\n msr ttbr0_el1, %0\n isb" :: "r"(root) : "memory");
}

static inline uintptr_t stack_pointer(void)
{
    uintptr_t sp;
    asm volatile("mov %0, sp" : "=r"(sp));
    return sp;
}

static inline uint32_t crc32c_8(uint32_t sum, uint64_t v)
{
    asm(".arch_extension crc\n crc32cx %w0, %w0, %1" : "+r"(sum) : "r"(v));
    return sum;
}
static inline uint32_t crc32c_1(uint32_t sum, unsigned char v)
{
    asm(".arch_extension crc\n crc32cb %w0, %w0, %w1" : "+r"(sum) : "r"(v));
    return sum;
}

// The machines so far have a virtio device for this.
static inline bool cpu_random(void *to, size_t size) { (void)to, (void)size; return false; }
