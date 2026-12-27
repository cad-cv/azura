// The interrupt interface of kernel/irq.h on local APICs, with I/O APIC lines
// for COM1 and PCI functions that send no messages. Interrupts are acknowledged
// as they arrive: intc_note, called from entry.S, notes the vector for gic_ack.
// A shared line is level triggered, so it stays masked until gic_eoi.
#include <kernel/smp.h>
#include <kernel/driver.h>
#include <kernel/boot.h>
#include "boot.h"

static volatile uint32_t *window; // NULL with x2APIC
static unsigned messages = MSI_VECTOR;
enum { ID = 2, EOI = 0xb, SPURIOUS = 0xf, COMMAND = 0x30, LINT0 = 0x35, LINT1, FAULT = 0x37, TIMER = 0x32 };
#define DEADLINE 0x6e0
#define LEVEL (1 << 15)
#define MASKED (1 << 16)

static void set(unsigned reg, uint64_t v)
{
    if (!window)
        wrmsr(0x800 + reg, v);
    else {
        if (reg == COMMAND)
            window[0x310 / 4] = v >> 32 << 24;
        window[reg * 4] = v;
    }
}

static uint32_t get(unsigned reg)
{
    return window ? window[reg * 4] : rdmsr(0x800 + reg);
}

// Drivers ask for interrupts long before gic_cpu, all on the boot CPU.
static unsigned boot_apic(void)
{
    static bool known;
    if (!known) {
        known = true;
        // Only leaf 11 has all bits of it.
        struct cpuid wide = cpuid(0, 0).a >= 11 ? cpuid(11, 0) : (struct cpuid){0};
        cpus[0].arch.apic = wide.b ? wide.d : cpuid(1, 0).b >> 24;
        if (machine()->ioapic)
            map_device(machine()->ioapic, PAGE_SIZE);
    }
    return cpus[0].arch.apic;
}

static void route(unsigned pin, unsigned vector, unsigned to)
{
    if (!machine()->ioapic)
        return;
    volatile uint32_t *io = direct(machine()->ioapic);
    io[0] = 0x11 + 2 * pin;
    io[4] = to << 24;
    io[0] = 0x10 + 2 * pin;
    io[4] = vector; // edge unless told, active high, physical destination
}

static bool shared(unsigned vector)
{
    return (vector >= LINE_VECTOR && vector < LINE_VECTOR + 4) || vector == POWER_VECTOR;
}

static void line(unsigned vector, unsigned flags)
{
    const struct machine *m = machine();
    if (vector == POWER_VECTOR) {
        route(m->sci_gsi - m->ioapic_base, vector | (m->sci_low ? 1 << 13 : 0) | (m->sci_edge ? 0 : LEVEL) | flags,
              boot_apic());
        return;
    }
    route(LINE_GSI + vector - LINE_VECTOR - machine()->ioapic_base, vector | LEVEL | flags, boot_apic());
}

void apic_setup(void)
{
    const struct machine *m = machine();
    if (!(cpuid(1, 0).c >> 21 & 1)) {
        map_device(m->apic, PAGE_SIZE);
        window = direct(m->apic);
    }
    boot_apic();
    outb(0x21, 0xff); // the old controllers stay silent
    outb(0xa1, 0xff);
}

void gic_cpu(void)
{
    struct cpu *c = this_cpu();
    if (!c->id)
        apic_setup();
    uint64_t base = rdmsr(0x1b) | 1 << 11;
    wrmsr(0x1b, base);
    if (!window)
        wrmsr(0x1b, base | 1 << 10);
    set(SPURIOUS, 0x100 | SPURIOUS_VECTOR);
    set(8, 0); // task priority
    set(LINT0, 1 << 16);
    set(LINT1, 4 << 8); // NMI
    set(FAULT, 1 << 16);
    set(TIMER, 2 << 17 | TIMER_VECTOR); // TSC deadline
    sync_cpus();
    c->arch.apic = window ? get(ID) >> 24 : get(ID);
}

void timer_program(uint64_t at)
{
    wrmsr(DEADLINE, at == UINT64_MAX ? 0 : at ? at : 1); // zero turns it off
}

bool intc_note(unsigned vector)
{
    struct cpu *c = this_cpu();
    if (vector == SPURIOUS_VECTOR || vector < TIMER_VECTOR)
        return true;
    c->arch.noted[vector / 64] |= 1UL << vector % 64;
    if (shared(vector))
        line(vector, MASKED);
    set(EOI, 0);
    return c->arch.collect;
}

uint32_t gic_ack(unsigned *id)
{
    struct cpu *c = this_cpu();
    for (unsigned i = 0; i < 4; i++)
        if (c->arch.noted[i]) {
            unsigned vector = i * 64 + __builtin_ctzl(c->arch.noted[i]);
            c->arch.noted[i] &= c->arch.noted[i] - 1;
            *id = vector == KICK_VECTOR ? 0 : vector;
            return vector;
        }
    *id = NO_IRQ;
    return 0;
}

void gic_eoi(uint32_t token)
{
    if (shared(token)) // intc_note did the rest
        line(token, 0);
}

bool irq_noted(void)
{
    const volatile uint64_t *n = this_cpu()->arch.noted;
    return n[0] | n[1] | n[2] | n[3];
}

// Nothing but a kick came, whose work is done by entering the kernel.
bool irq_kicked(void)
{
    uint64_t *n = this_cpu()->arch.noted, bit = 1UL << KICK_VECTOR % 64;
    unsigned at = KICK_VECTOR / 64;
    for (unsigned i = 0; i < 4; i++)
        if (n[i] != (i == at ? bit : 0))
            return false;
    n[at] = 0;
    return true;
}

// STI takes effect behind the next instruction, so nothing slips in before HLT.
void irq_wait(void)
{
    struct arch_cpu *a = &this_cpu()->arch;
    a->collect = true;
    while (!irq_noted())
        asm volatile("sti\n hlt\n cli" ::: "memory");
    a->collect = false;
}

bool irq_waiting(void)
{
    struct arch_cpu *a = &this_cpu()->arch;
    a->collect = true;
    asm volatile("sti\n pause\n cli" ::: "memory");
    a->collect = false;
    return irq_noted();
}

unsigned gic_cpus(void)
{
    return machine()->cpus ? machine()->cpus : 1;
}

static void command(unsigned apic, uint32_t what)
{
    if (window)
        while (window[0x300 / 4] & 1 << 12)
            cpu_relax();
    set(COMMAND, (uint64_t)apic << 32 | what);
}

void gic_sgi(unsigned cpu)
{
    command(cpus[cpu].arch.apic, 1 << 14 | KICK_VECTOR);
}

// The pin of COM1 follows from the ACPI tables, those of PCI from pci_find_host.
void enable_spi(unsigned id)
{
    const struct machine *m = machine();
    if (id == UART_VECTOR)
        route(m->uart_gsi - m->ioapic_base, id, this_cpu()->arch.apic);
    else if (shared(id))
        line(id, 0);
}

unsigned gic_version(void)
{
    return window ? 1 : 2; // xAPIC or x2APIC
}

unsigned gic_msi(unsigned function, uint64_t *address, uint32_t *data)
{
    (void)function;
    if (messages >= KICK_VECTOR)
        return 0;
    *address = 0xfee00000 | (boot_apic() & 0xff) << 12;
    *data = messages;
    return messages++;
}

static void delay(uint64_t ns, const unsigned *until)
{
    uint64_t start = monotonic_ns();
    while (monotonic_ns() - start < ns && !(until && __atomic_load_n(until, __ATOMIC_ACQUIRE)))
        cpu_relax();
}

// Start a CPU as Intel describes: INIT, then the page of trampoline.S twice.
// The pause after INIT is long, so the first call sends it to all of them.
long cpu_on(unsigned id, uintptr_t entry, uintptr_t context)
{
    static bool reset;
    extern char trampoline[], trampoline_end[], trampoline_table[];
    const struct machine *m = machine();
    uint32_t boot = cpus[0].arch.apic;
    if (!reset) {
        for (unsigned i = 0, n = 0; i < m->cpus; i++)
            if (m->ids[i] != boot && ++n < MAX_CPUS)
                command(cpus[n].arch.apic = m->ids[i], 0x4500);
        delay(10000000, NULL);
        reset = true;
    }
    uintptr_t page = low_page();
    if (!page || id >= m->cpus)
        return -ENODEV;
    uint32_t apic = cpus[id].arch.apic;
    memcpy(direct(page), trampoline, trampoline_end - trampoline);
    uint64_t *values = (uint64_t *)((char *)direct(page) + (trampoline_table - trampoline));
    values[0] = mmu_boot_table();
    values[1] = entry;
    values[2] = context;
    sync_cpus();
    for (unsigned i = 0; i < 2 && !__atomic_load_n(&cpus[id].online, __ATOMIC_ACQUIRE); i++) {
        command(apic, 0x4600 | page >> 12);
        delay(i ? 200000 : 100000000, &cpus[id].online);
    }
    return 0;
}
