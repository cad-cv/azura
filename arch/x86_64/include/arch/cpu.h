// Barriers, interrupt masking, the counter and TLB maintenance of x86_64.
// Every architecture offers the same names, generic code uses nothing else.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct tss {
    uint32_t reserved;
    uint64_t rsp0, rsp1, rsp2, reserved2, ist[7], reserved3;
    uint16_t reserved4, iomap;
} __attribute__((packed));

// Behind struct cpu.stack at offset 0. entry.S knows the offsets of the first.
struct arch_cpu {
    void *self;           // 8
    uint64_t scratch;     // 16
    uint64_t kernel_cr3;  // 24
    uint64_t user_cr3;    // 32, with the bit that keeps the TLB
    uint32_t pad;         // 40
    struct tss tss;       // 44, so rsp0 is at 48
    uint64_t *top;        // this CPU's PML4, its first entry is the user's
    bool flush;           // drop user translations on the way out
    bool collect;         // interrupts only leave a note
    uint64_t noted[4];    // vectors that intc_note saw, for gic_ack
    uint64_t gdt[9];
    unsigned apic;
};
#define VIRTIO_MMIO_SLOTS 0 // all devices are on PCI
#define VIRTIO_MMIO_BASE 0UL

static inline void *cpu_self(void)
{
    void *c;
    asm volatile("mov %%gs:8, %0" : "=r"(c));
    return c;
}

static inline void outb(uint16_t port, uint8_t v) { asm volatile("outb %0, %1" :: "a"(v), "Nd"(port)); }
static inline void outw(uint16_t port, uint16_t v) { asm volatile("outw %0, %1" :: "a"(v), "Nd"(port)); }
static inline void outl(uint16_t port, uint32_t v) { asm volatile("outl %0, %1" :: "a"(v), "Nd"(port)); }
static inline uint8_t inb(uint16_t port)
{
    uint8_t v;
    asm volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
static inline uint16_t inw(uint16_t port)
{
    uint16_t v;
    asm volatile("inw %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
static inline uint32_t inl(uint16_t port)
{
    uint32_t v;
    asm volatile("inl %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
static inline uint64_t rdmsr(uint32_t reg)
{
    uint32_t lo, hi;
    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(reg));
    return (uint64_t)hi << 32 | lo;
}
static inline void wrmsr(uint32_t reg, uint64_t v)
{
    asm volatile("wrmsr" :: "c"(reg), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)) : "memory");
}
struct cpuid { uint32_t a, b, c, d; };
static inline struct cpuid cpuid(uint32_t leaf, uint32_t sub)
{
    struct cpuid r;
    asm volatile("cpuid" : "=a"(r.a), "=b"(r.b), "=c"(r.c), "=d"(r.d) : "a"(leaf), "c"(sub));
    return r;
}

// Stores become visible in order and loads happen in order. Only a store
// before a load needs a fence.
static inline void sync_device(void) { asm volatile("mfence" ::: "memory"); }
static inline void sync_dma(void) { asm volatile("mfence" ::: "memory"); }
static inline void sync_cpus(void) { asm volatile("mfence" ::: "memory"); }
static inline void sync_loads(void) { asm volatile("" ::: "memory"); }
static inline void sync_stores(void) { asm volatile("" ::: "memory"); }

static inline void irq_enable(void) { asm volatile("sti" ::: "memory"); }
static inline void irq_disable(void) { asm volatile("cli" ::: "memory"); }
static inline void irq_disable_all(void) { asm volatile("cli" ::: "memory"); }
static inline uint64_t irq_save(void)
{
    uint64_t flags;
    asm volatile("pushfq\n popq %0\n cli" : "=r"(flags) :: "memory");
    return flags & 0x200;
}
static inline void irq_restore(uint64_t flags)
{
    if (flags)
        irq_enable();
}

// Spinning: cpu_pause may sleep until cpu_wake of another CPU.
static inline void cpu_pause(void) { asm volatile("pause"); }
static inline void cpu_wake(void) {}
static inline void cpu_relax(void) { asm volatile("pause"); }
static inline void cpu_halt(void) { asm volatile("hlt"); }
// With interrupts masked: sleep until one is pending, and look for one.
// intc_ack then takes it. HLT needs them unmasked, so entry.S only notes them.
void irq_wait(void);
bool irq_waiting(void);
bool irq_kicked(void); // true, and it is acknowledged, if only cpu_kick interrupted
static inline void kick_prepare(void) { sync_cpus(); }

// Enter exception_dispatch with kind 2.
static inline void scheduler_trap(void) { asm volatile("int $0x2f" ::: "memory"); }

static inline uint64_t counter_read(void)
{
    uint32_t lo, hi;
    asm volatile("lfence\n rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return (uint64_t)hi << 32 | lo;
}
extern uint64_t tsc_frequency;
static inline uint64_t counter_frequency(void) { return tsc_frequency; }
// Interrupt this CPU once the counter reaches at, at once if it has.
void timer_program(uint64_t at);

// Translations of user space on this CPU. User tables are detached meanwhile.
void tlb_flush_user(uintptr_t root);
void tlb_flush_pages(uintptr_t start, uintptr_t end);
uint64_t user_cr3(void);
static inline void user_attach(uintptr_t root)
{
    (void)root; // tlb_flush_user has put it into place
    asm volatile("mov %0, %%cr3" :: "r"(user_cr3()) : "memory");
}

static inline uintptr_t stack_pointer(void)
{
    uintptr_t sp;
    asm volatile("mov %%rsp, %0" : "=r"(sp));
    return sp;
}

static inline uint32_t crc32c_8(uint32_t sum, uint64_t v)
{
    uint64_t wide = sum;
    asm("crc32q %1, %0" : "+r"(wide) : "r"(v));
    return wide;
}
static inline uint32_t crc32c_1(uint32_t sum, unsigned char v)
{
    asm("crc32b %1, %0" : "+r"(sum) : "q"(v));
    return sum;
}

// Fill a buffer of whole words from RDRAND, false without it.
bool cpu_random(void *to, size_t size);
