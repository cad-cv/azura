// memcpy, memset and memmove of x86_64. Long runs use the string instructions,
// which current CPUs move in whole cache lines.
#include <stddef.h>
#include <stdint.h>

typedef uint64_t __attribute__((aligned(1), may_alias)) word;

// Ascending, so memmove can use it for a destination below the source.
void *memcpy(void *dst, const void *src, size_t n)
{
    unsigned char *d = dst;
    const unsigned char *s = src;
    if (n >= 256) {
        asm volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) :: "memory");
        return dst;
    }
    for (; n >= 8; n -= 8, d += 8, s += 8)
        *(word *)d = *(const word *)s;
    for (; n; n--)
        *(volatile unsigned char *)d++ = *s++;
    return dst;
}

void *memset(void *dst, int c, size_t n)
{
    unsigned char *d = dst;
    if (n >= 128) {
        asm volatile("rep stosb" : "+D"(d), "+c"(n) : "a"(c) : "memory");
        return dst;
    }
    uint64_t v = (unsigned char)c * 0x0101010101010101UL;
    for (; n >= 8; n -= 8, d += 8)
        *(volatile word *)d = v;
    for (; n; n--)
        *(volatile unsigned char *)d++ = c;
    return dst;
}

void *memmove(void *dst, const void *src, size_t n)
{
    if ((uintptr_t)dst - (uintptr_t)src >= n)
        return memcpy(dst, src, n);
    for (; n >= 8; n -= 8) {
        uint64_t v = *(const volatile word *)((const char *)src + n - 8);
        *(volatile word *)((char *)dst + n - 8) = v;
    }
    while (n--)
        ((volatile char *)dst)[n] = ((const char *)src)[n];
    return dst;
}
