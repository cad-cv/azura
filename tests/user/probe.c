// check verifies the Linux entry contract then selects a probe by argv.
// Calls use the actual SVC ABI, with no kernel or libc dependencies.
#include <stdint.h>
typedef unsigned long word;
extern void _start(void);
extern int worker(word id, word *mailbox);
static volatile word bss[600];

// Numbers are those of arm64, NR has the ones of x86_64.
#ifdef __x86_64__
#define KERNEL_TEXT 0xffff800002000000UL
#define NR(n) ((n) == 56 ? 257 : (n) == 57 ? 3 : (n) == 63 ? 0 : (n) == 64 ? 1 : (n) == 155 ? 121 : (n) == 156 ? 124 : \
               (n) == 167 ? 157 : (n) == 172 ? 39 : (n) == 173 ? 110 : (n))
static long call(long nr, word fd, const void *p, word count)
{
    long result;
    asm volatile("syscall" : "=a"(result) : "a"(NR(nr)), "D"(fd), "S"(p), "d"(count) : "rcx", "r11", "memory");
    return result;
}
#else
#define KERNEL_TEXT 0xffffff8040200000UL
static long call(long nr, word fd, const void *p, word count)
{
    register word x8 asm("x8") = nr, x0 asm("x0") = fd, x2 asm("x2") = count;
    register const void *x1 asm("x1") = p;
    asm volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
    return x0;
}
#endif

// An address that the compiler cannot reason about.
static word hidden(word address)
{
    asm volatile("" : "+r"(address));
    return address;
}

static int proc_stat(void)
{
    char buf[1024];
    if (call(167, 15, "a) b (c", 0))
        return 20;
    long fd = call(56, -100, "/proc/self/stat", 0);
    long n = call(63, fd, buf, sizeof buf);
    if (fd < 0 || n <= 0 || n >= 1024 || call(57, fd, 0, 0))
        return 21;
    char *p = buf;
    word fields[53];
    for (unsigned i = 1; i <= 52; i++) {
        if (i == 2) {
            const char *s = "(a) b (c)";
            while (*s)
                if (*p++ != *s++)
                    return 22;
        } else if (i == 3) {
            if (*p++ != 'R')
                return 23;
        } else {
            if (*p < '0' || *p > '9')
                return 24;
            word v = 0;
            while (*p >= '0' && *p <= '9')
                v = 10 * v + *p++ - '0';
            fields[i] = v;
        }
        if (*p++ != (i == 52 ? '\n' : ' '))
            return 25;
    }
    return p == buf + n && fields[1] == (word)call(172, 0, 0, 0) &&
                   fields[4] == (word)call(173, 0, 0, 0) && fields[5] == (word)call(155, 0, 0, 0) &&
                   fields[6] == (word)call(156, 0, 0, 0) && fields[7] == 1281 && fields[20] == 1 &&
                   fields[24] >= 3 && fields[23] > fields[24] * 4096
               ? 42
               : 26;
}

int check(word *sp)
{
    if ((word)sp % 16 || sp[0] != 2 || *(char *)sp[1] != 'p' || sp[3] ||
        *(char *)sp[4] != 'E' || sp[5] || bss[599])
        return 10;
    bss[599] = 42;
    unsigned seen = 0;
    for (word *p = sp + 6; p[0]; p += 2) {
        switch (p[0]) {
        case 3: if (*(unsigned *)p[1] == 6) seen |= 1; break;
        case 4: if (p[1] == 56) seen |= 2; break;
        case 5: if (p[1] >= 3) seen |= 4; break;
        case 6: if (p[1] == 4096) seen |= 8; break;
        case 9: if (p[1] == (word)_start) seen |= 16; break;
        case 23: if (!p[1]) seen |= 32; break;
        case 25: if (*(word *)p[1]) seen |= 64; break;
        }
    }
    if (seen != 127)
        return 11;
    char mode = *(char *)sp[2];
    switch (mode) {
    case 's':
        return proc_stat();
    case 'n': (void)*(volatile word *)hidden(0); break;
    case 'k': return *(volatile unsigned *)KERNEL_TEXT;
    case 'b':
    case 'c':
    case 'e': {
        // Check x0 in EL0, then prove this caller can still write and exit.
        const word top = 1UL << 39;
        if (mode == 'b' && call(64, 1, (void *)1, 8) != -14)
            return 15;
        if (mode == 'c' && call(64, 2, (void *)(top - 4), 8) != -14)
            return 16;
        if (mode == 'e') {
            for (unsigned i = 0; i < 8; i++)
                if (call(64, 1, 0, 1) != -14 ||
#ifdef __x86_64__
                    call(64, 2, (void *)KERNEL_TEXT, 8) != -14 ||
#else
                    call(64, 2, (void *)0xffffff8040200000UL, 8) != -14 ||
#endif
                    call(64, 1, (void *)(UINTPTR_MAX - 1), 8) != -14)
                    return 17;
        }
        static const char ok[] = "continued after EFAULT\n";
        return call(64, 1, ok, sizeof ok - 1) == sizeof ok - 1 ? 43 : 18;
    }
    case 'r': *(volatile unsigned *)_start = 0; break;
    case 'x': ((void (*)(void))bss)(); break;
    case '1': case '2': return worker(mode - '0', sp - 512);
    case 'h':
        if (call(172, 0, 0, 0) <= 0 || call(63, 0, 0, 0) != 0 || call(9999, 0, 0, 0) != -38)
            return 12;
        return call(64, 1, "hello EL0\n", 10) == 10 ? 42 : 13;
    }
    return 14;
}

#ifdef STATIC_PIE
// This probe has no interpreter. Resolve its local GOT before checking AT_ENTRY.
extern word _DYNAMIC[] __attribute__((visibility("hidden")));
extern char __ehdr_start[] __attribute__((visibility("hidden")));
void relocate(void)
{
    word base = (word)__ehdr_start, *rela = 0, size = 0;
    for (word *d = _DYNAMIC; d[0]; d += 2) {
        if (d[0] == 7)
            rela = (word *)(base + d[1]);
        if (d[0] == 8)
            size = d[1];
    }
    while (size) {
#ifdef __x86_64__
        if (rela[1] != 8)
#else
        if (rela[1] != 1027)
#endif
            __builtin_trap();
        *(word *)(base + rela[0]) = base + rela[2];
        size -= 24;
        rela += 3;
    }
}
#endif
