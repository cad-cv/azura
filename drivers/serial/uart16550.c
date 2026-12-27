// COM1 console with synchronous TX and interrupt-driven RX.
#include <kernel/tty.h>
#include <kernel/boot.h>
#include <arch/cpu.h>

#define COM1 0x3f8
enum { BYTE, ENABLE, QUEUE, LINE, MODEM, STATUS };

static void transmit(char c)
{
    while (!(inb(COM1 + STATUS) & 32))
        ;
    outb(COM1 + BYTE, c);
}

void serial_init(void)
{
    outb(COM1 + ENABLE, 0);
    outb(COM1 + LINE, 0x80); // divisor
    outb(COM1 + BYTE, 1);    // 115200 baud
    outb(COM1 + ENABLE, 0);
    outb(COM1 + LINE, 3);    // 8N1
    outb(COM1 + QUEUE, 0xc7); // on and empty, interrupt at 14 bytes or a pause
    outb(COM1 + MODEM, 0xb); // DTR, RTS and OUT2, which gates the interrupt
    outb(COM1 + ENABLE, 1);  // RX
    transmit('\n'); // the firmware leaves the cursor anywhere
}

const struct console serial_console = { .putc = transmit };

// The line is edge triggered, so go on until the UART has nothing to report.
void serial_irq(void)
{
    do {
        while (inb(COM1 + STATUS) & 1) {
            unsigned c = inb(COM1 + BYTE);
            if (c == 20) // Ctrl-T
                task_dump();
            else
                tty_receive(c);
        }
    } while (!(inb(COM1 + QUEUE) & 1));
}
