// What the kernel cases need from each architecture: sleeping, an undefined
// and a breakpoint instruction, a returning one and the look of a mapping.
#pragma once
#include <arch/cpu.h>
#include <arch/layout.h>
#include <kernel/mm.h>

#ifdef __x86_64__
#define RETURN_CODE 0xc3c3c3c3 // RET
// The leaf entry of an address in the tables that the CPU uses now, or 0.
static inline uint64_t leaf(uintptr_t va)
{
    uint64_t e;
    asm volatile("mov %%cr3, %0" : "=r"(e));
    for (int shift = 39; shift >= 12; shift -= 9) {
        e = ((volatile uint64_t *)(KBASE + (e & 0xffffffffff000)))[va >> shift & 511];
        if (!(e & 1) || (shift < 39 && e & 128) || shift == 12)
            return e & 1 ? e : 0;
    }
    return 0;
}
static inline bool mapped(uintptr_t va) { return leaf(va); }
static inline void code_sync(volatile void *p) { (void)p; }
#define BREAKPOINT() asm volatile("mov $0xabcd, %%edi\n int3" ::: "rdi")
#define UNDEFINED() asm volatile("ud2")
#else
#define SYS(reg) ({ uint64_t v; asm volatile("mrs %0, " #reg : "=r"(v)); v; })
#define RETURN_CODE 0xd65f03c0 // RET
static inline void code_sync(volatile void *p)
{
    asm volatile("dc cvau, %0\n dsb ish\n ic iallu\n dsb ish\n isb" :: "r"(p) : "memory");
}
#define BREAKPOINT() asm volatile("mov x9, #0xabcd\n brk #0x1234" ::: "x9")
#define UNDEFINED() asm volatile(".inst 0") // permanently undefined
#endif
