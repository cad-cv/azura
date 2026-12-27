// Names and system calls of the arm64 vDSO.
#pragma once
#define VDSO_NAME(name) __kernel_##name
#define CALL_GETTIME 113

static inline long vdso_call(long nr, long a, long b)
{
    register long x8 asm("x8") = nr;
    register long x0 asm("x0") = a;
    register long x1 asm("x1") = b;
    asm volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1) : "memory", "cc");
    return x0;
}
