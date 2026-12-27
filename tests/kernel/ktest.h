// Ktest API. KASSERT_EQ captures both operands exactly once.
// ktest_run dispatches the case selected by the build.
#pragma once
#include <kernel/boot.h>

_Noreturn void ktest_run(void);
_Noreturn void fail(const char *where, uint64_t actual, uint64_t expected);
#define STR_INNER(x) #x
#define STR(x) STR_INNER(x)
#define KASSERT_EQ(a, b) do {                                            \
    uint64_t actual_ = (uint64_t)(a);                                    \
    uint64_t expected_ = (uint64_t)(b);                                  \
    if (actual_ != expected_)                                            \
        fail(__FILE__ ":" STR(__LINE__) " " #a " == " #b,                \
             actual_, expected_);                                        \
} while (0)
#define KASSERT(cond) KASSERT_EQ(!!(cond), 1)

void pages(void);
void heap(void);
void ram(void);
void copies(void);
void mappings(void);
void mmio(void);
void fault_ro(void);
void fault_nx(void);
void fault_unmapped(void);
void user_io(void);
void proc_stat(void);
void user_faults(void);
void user_preempt(void);
void user_copy(void);
void user_efault(void);
void elf_bad(void);
void musl_run(void);
void tty_input(void);
