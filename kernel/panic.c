// panic_dump reports an explicit panic at EL1 and stops the guest.
#include <kernel/boot.h>
#include <kernel/smp.h>


static int owner = -1; // the CPU that reports
static unsigned parked; // how many

// Called while spinning for the kernel lock, on releasing it and before each
// console character, so no CPU runs on for long or prints into the report.
void panic_stop(void)
{
    int cpu = __atomic_load_n(&owner, __ATOMIC_ACQUIRE);
    if (cpu < 0 || cpu == (int)this_cpu()->id)
        return;
    irq_disable_all();
    __atomic_fetch_add(&parked, 1, __ATOMIC_RELEASE);
    for (;;)
        cpu_halt();
}

// Losers of the race never return. A kick gets the others out of EL0 and WFI.
// A CPU looping in the kernel cannot be interrupted, so do not insist.
void panic_claim(void)
{
    irq_disable_all();
    int cpu = -1, me = this_cpu()->id;
    if (!__atomic_compare_exchange_n(&owner, &cpu, me, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        panic_stop();
        return;
    }
    if (cpu_count == 1)
        return;
    for (unsigned i = 0; i < cpu_count; i++)
        if ((int)i != me)
            cpu_kick(i);
    cpu_wake();
    uint64_t start = monotonic_ns();
    while (__atomic_load_n(&parked, __ATOMIC_ACQUIRE) < cpu_count - 1 &&
           monotonic_ns() - start < 100000000)
        ;
    print("\n"); // another CPU may have stopped inside a line
}

void decode(uint64_t esr)
{
    unsigned ec = (esr >> 26) & 63;
    unsigned iss = esr & 0x1ffffff;
    print(" EC=");
    hex(ec);
    print(" ISS=");
    hex(iss);
    switch (ec) {
    case 0x00:
        print(" unknown class, no defined syndrome");
        break;
    case 0x15:
    case 0x3c:
        print(ec == 0x15 ? " SVC immediate=" : " BRK immediate=");
        hex(iss & 0xffff);
        break;
    case 0x20:
    case 0x21:
    case 0x24:
    case 0x25:
        print(ec & 1 ? " same EL" : " lower EL");
        if (ec < 0x24)
            print(" instruction abort");
        else
            print(iss & 64 ? " data write abort" : " data read abort");
        switch (iss & 0x3c) {
        case 0: print(" address size"); break;
        case 4: print(" translation"); break;
        case 8: print(" access flag"); break;
        case 12: print(" permission"); break;
        default: print(" fault status="); hex(iss & 63); return;
        }
        print(" level=");
        hex(iss & 3);
        break;
    default:
        print(" unrecognized exception syndrome");
    }
}

static void trace(uintptr_t fp)
{
    extern char stack_bottom[], stack_top[];
    for (int i = 0; i < 16; i++) {
        if ((fp & 15) || fp < (uintptr_t)stack_bottom ||
            fp > (uintptr_t)stack_top - 16)
            break;
        const uintptr_t *frame = (const uintptr_t *)fp;
        print(" ");
        hex(frame[1]);
        if (frame[0] <= fp)
            break;
        fp = frame[0];
    }
}

_Noreturn void panic_dump(const char *reason, const uint64_t *regs)
{
    static bool dumping;
    panic_claim();
    print(dumping ? "NESTED PANIC: " : "KERNEL PANIC: ");
    print(reason);
    print("\n");
    if (dumping) // the report itself faulted
        shutdown(1);
    dumping = true;
    for (unsigned i = 0; i < 32; i++) {
        char name[] = { 'x', '0' + i / 10, '0' + i % 10, '=', 0 };
        print(i == 31 ? "sp=" : name);
        hex(regs[i]);
        print(i % 2 ? "\n" : " ");
    }
    // Without an exception these registers may describe an earlier event.
    struct panic_state state = panic_state(regs);
    uint64_t esr = state.esr;
    print("ESR_EL1=");
    hex(esr);
    decode(esr);
    print("\nFAR_EL1=");
    hex(state.far);
    print(" ELR_EL1=");
    hex(state.elr);
    print("\nBacktrace: ");
    hex(regs[30]);
    trace(regs[29]);
    print("\n");
    shutdown(1);
}
