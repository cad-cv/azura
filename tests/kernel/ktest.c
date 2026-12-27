// Boot-time test table and assertion reporting.
#include "ktest.h"
#include "machine.h"
#include <kernel/irq.h>
#include <kernel/smp.h>

_Noreturn void fail(const char *where, uint64_t actual, uint64_t expected)
{
    print("TEST_FAIL: ");
    print(where);
    print(" actual=");
    hex(actual);
    print(" expected=");
    hex(expected);
    print("\n");
    shutdown(1);
}

static void smoke(void)
{
    unsigned count = 0;
    KASSERT_EQ(++count, 1);
    KASSERT(count == 1);
}

volatile uint64_t bss_probe;

static void boot(void)
{
    extern char stack_bottom[], stack_top[], vectors[];
#ifdef __x86_64__
    // CPL 0, and gates that lead to the vectors.
    uint16_t cs;
    struct { uint16_t limit; uintptr_t base; } __attribute__((packed)) idt;
    asm volatile("mov %%cs, %0\n sidt %1" : "=r"(cs), "=m"(idt));
    uintptr_t sp = stack_pointer();
    KASSERT_EQ(cs & 3, 0);
    KASSERT(sp >= (uintptr_t)stack_bottom && sp <= (uintptr_t)stack_top);
    KASSERT(idt.base >= KBASE && idt.limit == 4095);
    const uint16_t *gate = (const uint16_t *)idt.base + 255 * 8;
    uintptr_t target = gate[0] | (uintptr_t)gate[3] << 16 | (uintptr_t)*(const uint32_t *)(gate + 4) << 32;
    KASSERT_EQ(target, vectors + 255 * 16);
    KASSERT_EQ(bss_probe, 0);
#else
    uintptr_t sp, el, base;
    asm volatile("mov %0, sp\n mrs %1, CurrentEL\n mrs %2, vbar_el1"
                 : "=r"(sp), "=r"(el), "=r"(base));
    KASSERT_EQ(el, 4);
    KASSERT_EQ(sp & 15, 0);
    KASSERT(sp >= (uintptr_t)stack_bottom && sp <= (uintptr_t)stack_top);
    KASSERT_EQ(base, vectors);
    KASSERT_EQ(base & 2047, 0);
    KASSERT_EQ(bss_probe, 0);
#endif
}

static void timer(void)
{
    KASSERT_EQ(timer_ticks(), 0);
    timer_start();
    while (timer_ticks() < 10)
        cpu_halt();
    irq_disable();
    KASSERT_EQ(timer_ticks(), 10);
}

static void boot_el2(void)
{
    boot();
    timer();
}

#ifdef __x86_64__
// The local APIC as GICv3 below: an interrupt to itself, then none, and
// message interrupts with a vector each.
static void apic(void)
{
    KASSERT(gic_cpus() >= 1);
    timer();
    unsigned id;
    gic_sgi(0);
    irq_wait();
    uint32_t token = gic_ack(&id);
    KASSERT_EQ(id, 0);
    gic_eoi(token);
    gic_ack(&id);
    KASSERT(id >= NO_IRQ && id < NO_IRQ + 4);
    uint64_t address;
    uint32_t data;
    unsigned first = gic_msi(8, &address, &data);
    KASSERT(first && address >> 20 == 0xfee && data >= 32 && data < 256);
    KASSERT_EQ(gic_msi(16, &address, &data), first + 1);
}
#endif

// The machine has GICv3 here, in gicv3_el2 with EL2 as well.
static void gicv3(void)
{
    KASSERT_EQ(gic_version(), 3);
    KASSERT(gic_cpus() >= 1);
    timer();
    unsigned id;
    gic_sgi(0);
    cpu_halt();
    uint32_t token = gic_ack(&id);
    KASSERT_EQ(id, 0);
    gic_eoi(token);
    gic_ack(&id);
    KASSERT(id >= NO_IRQ && id < NO_IRQ + 4);
    uint64_t address;
    uint32_t data;
    KASSERT_EQ(gic_msi(8, &address, &data), 8192);
    KASSERT_EQ(gic_msi(16, &address, &data), 8193);
}

static void gicv3_el2(void)
{
    boot();
    gicv3();
}

static void breakpoint(void)
{
    BREAKPOINT();
    KASSERT(0);
}

static void unhandled(void)
{
    UNDEFINED();
    KASSERT(0);
}

struct test {
    const char *name;
    void (*run)(void);
};
#define CASE(fn) { #fn, fn },
static const struct test cases[] = {
    CASE(tty_input)
    CASE(user_io)
    CASE(proc_stat)
    CASE(user_faults)
    CASE(user_preempt)
    CASE(user_copy)
    CASE(user_efault)
    CASE(elf_bad)
    CASE(smoke)
    CASE(boot)
    CASE(timer)
    CASE(boot_el2)
    CASE(gicv3)
    CASE(gicv3_el2)
#ifdef __x86_64__
    CASE(apic)
#endif
    CASE(breakpoint)
    CASE(unhandled)
    CASE(pages)
    CASE(heap)
    CASE(ram)
    CASE(copies)
    CASE(mappings)
    CASE(mmio)
    CASE(fault_ro)
    CASE(fault_nx)
    CASE(fault_unmapped)
};

_Noreturn void ktest_run(void)
{
#ifdef MUSL_FILE
    musl_run();
    print("TEST_PASS " TEST_NAME "\n");
    shutdown(0);
#endif
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
        const char *a = cases[i].name, *b = TEST_NAME;
        while (*a && *a == *b)
            a++, b++;
        if (*a || *b)
            continue;
        cases[i].run();
        print("TEST_PASS " TEST_NAME "\n");
        shutdown(0);
    }
    panic("unknown test " TEST_NAME);
}
