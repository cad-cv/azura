// memcpy, memset and memmove of arm64. They also run before the MMU is on.
#include <stddef.h>
#include <stdint.h>

// With the MMU off all memory is Device and unaligned accesses fault, so the
// compiler may not emit any (-mstrict-align). Normal memory allows them.
static inline int mapped(void)
{
    uint64_t control;
    asm volatile("mrs %0, sctlr_el1" : "=r"(control));
    return control & 1;
}

// Load a whole block before storing it. memmove relies on that and on the
// ascending order.
void *memcpy(void *dst, const void *src, size_t n)
{
    unsigned char *d = dst;
    const unsigned char *s = src;
    if (n >= 8 && !(((uintptr_t)d | (uintptr_t)s) & 7 && !mapped())) {
        uint64_t a, b, e, f;
        for (; n >= 64; n -= 64)
            asm volatile("ldp %2, %3, [%1]\n ldp %4, %5, [%1, #16]\n"
                         "stp %2, %3, [%0]\n stp %4, %5, [%0, #16]\n"
                         "ldp %2, %3, [%1, #32]\n ldp %4, %5, [%1, #48]\n"
                         "stp %2, %3, [%0, #32]\n stp %4, %5, [%0, #48]\n"
                         "add %1, %1, #64\n add %0, %0, #64"
                         : "+r"(d), "+r"(s), "=&r"(a), "=&r"(b), "=&r"(e), "=&r"(f) :: "memory");
        for (; n >= 16; n -= 16)
            asm volatile("ldp %2, %3, [%1], #16\n stp %2, %3, [%0], #16"
                         : "+r"(d), "+r"(s), "=&r"(a), "=&r"(b) :: "memory");
        if (n & 8)
            asm volatile("ldr %2, [%1], #8\n str %2, [%0], #8" : "+r"(d), "+r"(s), "=&r"(a) :: "memory");
        if (n & 4)
            asm volatile("ldr %w2, [%1], #4\n str %w2, [%0], #4" : "+r"(d), "+r"(s), "=&r"(a) :: "memory");
        n &= 3;
    }
    while (n--)
        *d++ = *s++;
    return dst;
}

void *memset(void *dst, int c, size_t n)
{
    unsigned char *d = dst;
    if (n >= 16) {
        uint64_t word = (unsigned char)c * 0x0101010101010101UL;
        for (; (uintptr_t)d & 7; n--)
            *d++ = c;
        for (; n >= 16; n -= 16, d += 16) {
            ((uint64_t *)d)[0] = word;
            ((uint64_t *)d)[1] = word;
        }
    }
    while (n--)
        *d++ = c;
    return dst;
}

void *memmove(void *dst, const void *src, size_t n)
{
    if (dst < src)
        return memcpy(dst, src, n);
    if (!((n | (uintptr_t)dst | (uintptr_t)src) & 7) || mapped())
        for (; n >= 16; n -= 16) {
            uint64_t a, b;
            asm volatile("ldp %0, %1, [%2]\n stp %0, %1, [%3]" : "=&r"(a), "=&r"(b)
                         : "r"((const char *)src + n - 16), "r"((char *)dst + n - 16) : "memory");
        }
    while (n) {
        n--;
        ((char *)dst)[n] = ((const char *)src)[n];
    }
    return dst;
}
