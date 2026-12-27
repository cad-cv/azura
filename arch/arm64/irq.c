// Interrupt dispatch and timer setup. CPU 0 owns SPIs, every CPU its own timer,
// see kernel/tick.c.
#include <kernel/irq.h>
#include <kernel/net.h>
#include <kernel/driver.h>
#include <kernel/disk.h>
#include <kernel/vfs.h>
#include <kernel/virtio.h>
#include <kernel/signal.h>
#include <kernel/boot.h>
#include <kernel/mm.h>
#include <kernel/user.h>
#include <kernel/smp.h>
#include <kernel/timer.h>

#define TIMER_IRQ 30
#define UART_IRQ 33

// This CPU's interrupt interface and timer.
void timer_cpu(void)
{
    gic_cpu();
    tick_start();
    asm volatile("msr cntp_ctl_el0, %0\n isb"
                 :: "r"(1UL) : "memory");
}

void timer_setup(void)
{
    uint64_t frequency;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
#ifndef CONFIG_KTEST
    klog(KERN_INFO, "GICv%u timer irq=%u frequency=%lu Hz tick=100 Hz", gic_version(), TIMER_IRQ, frequency);
#endif
    enable_spi(UART_IRQ);
    timer_cpu();
}

void timer_start(void)
{
    timer_setup();
    asm volatile("msr daifclr, #2" ::: "memory");
}

bool irq_dispatch(const uint64_t *regs)
{
    unsigned id;
    uint32_t token = gic_ack(&id);
    bool tick = false;
    tick_woken();
    if (id >= NO_IRQ && id < NO_IRQ + 4)
        return false; // special IDs require no EOI
    if (id == UART_IRQ)
        serial_irq();
    else if (id == TIMER_IRQ)
        tick = timer_irq();
    else if (id >= 16 && !devices_irq(id))
        panic_dump("unhandled IRQ", regs);
    gic_eoi(token);
    return tick;
}
