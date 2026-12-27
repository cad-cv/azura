// Interrupt dispatch and timer setup. CPU 0 gets the devices, every CPU its own
// timer, see kernel/tick.c.
#include <kernel/driver.h>
#include <kernel/smp.h>
#include <kernel/boot.h>
#include <kernel/timer.h>
#include "boot.h"

void timer_cpu(void)
{
    gic_cpu();
    tick_start();
}

void timer_setup(void)
{
    timer_cpu();
#ifndef CONFIG_KTEST
    klog(KERN_INFO, "%s timer irq=%u frequency=%lu Hz tick=100 Hz", gic_version() == 2 ? "x2APIC" : "APIC",
         TIMER_VECTOR, tsc_frequency);
#endif
    enable_spi(UART_VECTOR);
    button_enable();
}

void timer_start(void)
{
    timer_setup();
    irq_enable();
}

bool irq_dispatch(const uint64_t *regs)
{
    (void)regs;
    unsigned id;
    bool tick = false;
    tick_woken();
    for (uint32_t token; token = gic_ack(&id), id < NO_IRQ; gic_eoi(token)) {
        if (id == UART_VECTOR)
            serial_irq();
        else if (id == POWER_VECTOR)
            button_irq();
        else if (id == TIMER_VECTOR)
            tick |= timer_irq();
        else if (id >= 16 && !devices_irq(id))
            panic("unhandled IRQ");
    }
    return tick;
}
