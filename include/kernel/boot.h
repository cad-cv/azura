// Early kernel interfaces. Bind a console before printing,
// then call shutdown with a host-compatible status.
#pragma once
#include <stdint.h>

struct console {
    void (*putc)(char);
};
extern const struct console serial_console;
void console_bind(const struct console *device);
void print(const char *s);
void console_putc(char c);
void hex(uint64_t value);
_Noreturn void shutdown(unsigned status);
_Noreturn void panic(const char *reason);
void panic_claim(void); // only one CPU gets past this
void panic_stop(void);  // parks this CPU if another one panicked
void serial_init(void);
void timer_start(void);
uint64_t timer_ticks(void);
_Noreturn void panic_dump(const char *reason, const uint64_t *regs);
void serial_irq(void);
const char *boot_command(unsigned *len); // text of the boot loader, maybe without a terminator
void log_cpu(void);
void cpu_proc(unsigned cpu); // its part of /proc/cpuinfo, through emit
struct panic_state { uint64_t esr, far, elr; }; // syndrome, address and pc of the last exception
struct panic_state panic_state(const uint64_t *regs);

enum { KERN_ERR = 3, KERN_WARN, KERN_INFO = 6, KERN_DEBUG };
void klog(unsigned level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int legacy_visible(void);
extern char command_line[]; // bootargs as passed by the loader
void klog_legacy(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void log_level(unsigned);
void log_probe(unsigned long nr, const char *name, unsigned long op);
void log_boot(void);
_Noreturn void system_power(int reset);
void power_button(void); // from an interrupt
void power_work(void);
