// Early console output.
#include <kernel/boot.h>
#include <kernel/vfs.h>

static const struct console *active;

void console_bind(const struct console *device)
{
    active = device;
}

void print(const char *s)
{
    while (*s) {
        panic_stop();
        log_char(*s);
        if (*s == '\n')
            active->putc('\r');
        active->putc(*s++);
    }
}

void hex(uint64_t value)
{
    print("0x");
    char buf[17] = {0};
    for (int i = 0; i < 16; i++)
        buf[i] = "0123456789abcdef"[(value >> (60 - 4*i)) & 15];
    print(buf);
}

void console_putc(char c)
{
    panic_stop();
    active->putc(c);
}
