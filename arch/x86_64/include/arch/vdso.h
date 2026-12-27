// Names and system calls of the x86_64 vDSO.
#pragma once
#define VDSO_NAME(name) __vdso_##name
#define CALL_GETTIME 228
#define CALL_GETCPU 309

static inline long vdso_call(long nr, long a, long b)
{
    register long c asm("rdx") = 0;
    asm volatile("syscall" : "+a"(nr) : "D"(a), "S"(b), "r"(c) : "rcx", "r11", "memory");
    return nr;
}
