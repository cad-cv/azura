// Kernel line ring.
#include <kernel/sysno.h>
#include <kernel/vfs.h>
#include <kernel/boot.h>

#include <stdarg.h>

static unsigned priority = KERN_INFO, threshold = 5;
static bool configured;
static long cleared;

void log_level(unsigned level)
{
    threshold = level;
    configured = true;
}

#define CAP 65536
static char ring[CAP], line[1024];
static unsigned used;
static long first, end;
static uint64_t seq;

static char at(long pos)
{
    return ring[pos % CAP];
}

static long next_line(long pos)
{
    while (pos < end && at(pos++) != '\n') {}
    return pos;
}

static void append(char c)
{
    if (end - first == CAP)
        first = next_line(first);
    ring[end++ % CAP] = c;
}

static void number(uint64_t n)
{
    if (n >= 10)
        number(n / 10);
    append('0' + n % 10);
}

void log_char(char c)
{
    if (c != '\n') {
        if (used < sizeof line)
            line[used++] = c;
        return;
    }
    append('0' + priority);
    append(',');
    number(seq++);
    append(',');
    number(monotonic_ns() / 1000);
    append(',');
    append('-');
    append(';');
    for (unsigned i = 0; i < used; i++)
        append(line[i]);
    append('\n');
    used = 0;
}

static long copy(struct space *s, uintptr_t p, long pos, long stop)
{
    long count = stop - pos, part = CAP - pos % CAP;
    if (part > count)
        part = count;
    if (copy_to_user(s, p, ring + pos % CAP, part) ||
        (part < count && copy_to_user(s, p + part, ring, count - part)))
        return -EFAULT;
    return count;
}

long log_io(struct space *s, uintptr_t p, size_t len, long *cursor, bool write)
{
    if (write) {
        char buf[1024];
        if (len > sizeof buf)
            return -EINVAL;
        if (copy_from_user(s, buf, p, len))
            return -EFAULT;
        for (size_t i = 0; i < len; i++)
            log_char(buf[i]);
        if (len && buf[len-1] != '\n')
            log_char('\n');
        return len;
    }
    long start = *cursor < first ? first : *cursor;
    if (start >= end)
        return -EAGAIN;
    long stop = next_line(start);
    if ((size_t)(stop - start) > len)
        return -EINVAL;
    long ret = copy(s, p, start, stop);
    if (ret > 0)
        *cursor = stop;
    return ret;
}

long log_call(struct task *t, uint64_t *a)
{
    if (a[0] == 10)
        return CAP;
    if (a[0] != 3 && !capable(t, CAP_SYSLOG)) // reading stays open, as with dmesg_restrict=0
        return -EPERM;
    if (a[0] == 8) {
        if (a[2] < 1 || a[2] > 8)
            return -EINVAL;
        log_level(a[2]);
        return 0;
    }
    if (a[0] == 5) {
        cleared = end;
        return 0;
    }
    if (a[0] != 3 && a[0] != 4) {
        log_probe(SYS_syslog, "syslog", a[0]);
        return -ENOSYS;
    }
    int len = a[2];
    if (len < 0)
        return -EINVAL;
    long start = end, total = 0;
    while (start > first && start > cleared) {
        long pos = start - 1;
        while (pos > first && at(pos-1) != '\n')
            pos--;
        long text = pos;
        while (at(text++) != ';') {}
        if (total + start - text > len)
            break;
        total += start - text;
        start = pos;
    }
    uintptr_t out = a[1];
    while (start < end) {
        while (at(start++) != ';') {}
        long stop = next_line(start);
        long ret = copy(&t->proc->mm->space, out, start, stop);
        if (ret < 0)
            return ret;
        out += ret;
        start = stop;
    }
    if (a[0] == 4)
        cleared = end;
    return total;
}

// One record per call. Kernel callers run with IRQs masked, including
// device completion. Legacy print remains available for panic and test UART.
static void log_byte(char c, bool serial)
{
    log_char(c);
    if (serial) {
        if (c == '\n')
            console_putc('\r');
        console_putc(c);
    }
}

static void digits(unsigned long value, unsigned base, bool serial)
{
    if (value >= base)
        digits(value / base, base, serial);
    log_byte("0123456789abcdef"[value % base], serial);
}

static void record(unsigned level, bool serial, const char *fmt, va_list args)
{
    priority = level;
    while (*fmt) {
        if (*fmt != '%') {
            log_byte(*fmt++, serial);
            continue;
        }
        fmt++;
        bool wide = *fmt == 'l';
        fmt += wide;
        char type = *fmt++;
        if (type == 's') {
            const char *s = va_arg(args, const char *);
            while (*s) {
                log_byte(*s == '\n' || *s == '\r' ? '?' : *s, serial);
                s++;
            }
        } else if (type == 'd') {
            long n = va_arg(args, int);
            if (n < 0)
                log_byte('-', serial);
            digits(n < 0 ? -n : n, 10, serial);
        } else {
            unsigned long n = wide ? va_arg(args, unsigned long) : va_arg(args, unsigned);
            digits(n, type == 'x' ? 16 : 10, serial);
        }
    }
    log_byte('\n', serial);
    priority = KERN_INFO;
}

void klog(unsigned level, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    record(level, level < threshold, fmt, args);
    va_end(args);
}

// Keep pre-existing UART diagnostics until the user selects a threshold.
int legacy_visible(void)
{
    return !configured || KERN_INFO < threshold;
}

void klog_legacy(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    record(KERN_INFO, legacy_visible(), fmt, args);
    va_end(args);
}

void log_probe(unsigned long nr, const char *name, unsigned long op)
{
    static uint64_t until;
    static unsigned count;
    uint64_t now = monotonic_ns();
    if (now >= until) {
        until = now + 1000000000;
        count = 0;
    }
    if (count >= 8)
        return;
    count++;
    if (name)
        klog_legacy("[ENOSYS] nr=%lu name=%s op=%lu", nr, name, op);
    else
        klog_legacy("[ENOSYS] nr=%lu name=unknown", nr);
}
