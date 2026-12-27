// PL011 console with synchronous TX and interrupt-driven RX.
#include <kernel/tty.h>
#include <kernel/boot.h>
#include <kernel/mm.h>

static volatile uint32_t *const uart = (volatile uint32_t *)(KBASE + 0x09000000);

void serial_init(void)
{
    uart[0x30 / 4] = 0;
    uart[0x38 / 4] = 0;
    uart[0x44 / 4] = 0x7ff;
    uart[0x24 / 4] = 13; // 24 MHz at 115200 baud
    uart[0x28 / 4] = 1;
    uart[0x2c / 4] = 0x70; // 8N1, FIFO enabled
    uart[0x30 / 4] = 0x301; // UART, RX and TX enabled
    uart[0x38 / 4] = (1 << 4) | (1 << 6); // RX and receive timeout
}

static void transmit(char c)
{
    while (uart[0x18 / 4] & (1u << 5))
        ;
    uart[0] = c;
}

const struct console serial_console = { .putc = transmit };

void serial_irq(void)
{
    while (!(uart[0x18 / 4] & (1u << 4))) {
        unsigned c = uart[0] & 255;
        if (c == 20) // Ctrl-T
            task_dump();
        else
            tty_receive(c);
    }
    uart[0x44 / 4] = 1 << 6;
}
