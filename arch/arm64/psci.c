// shutdown powers the machine off and tells the test runner the outcome before.
#include <kernel/boot.h>
#include <kernel/smp.h>
#include <kernel/vfs.h>

_Noreturn void shutdown(unsigned status)
{
#ifdef CONFIG_KTEST
    // PSCI has no status and semihosting needs emulation, so the last line of
    // the serial output carries it. tests/run.py looks for it.
    print(status ? "\n[exit] 1\n" : "\n[exit] 0\n");
#else
    (void)status;
#endif
    system_power(0);
}

// QEMU answers SMC instead of HVC when the machine has EL2.
static long psci(uint64_t function, uint64_t a, uint64_t b, uint64_t c)
{
    unsigned len;
    const char *method = fdt_find("psci", "method", &len);
    register uint64_t x0 asm("x0") = function;
    register uint64_t x1 asm("x1") = a;
    register uint64_t x2 asm("x2") = b;
    register uint64_t x3 asm("x3") = c;
    if (method && same(method, "smc"))
        asm volatile("dsb sy\n smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :: "memory");
    else
        asm volatile("dsb sy\n hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :: "memory");
    return x0;
}

bool cpu_prepare(struct cpu *c)
{
    (void)c;
    return true;
}

long cpu_on(unsigned id, uintptr_t entry, uintptr_t context)
{
    return psci(0xc4000003, id, entry, context);
}

_Noreturn void system_power(int reset)
{
    psci(reset ? 0x84000009 : 0x84000008, 0, 0, 0);
    for (;;)
        asm volatile("wfe");
}
