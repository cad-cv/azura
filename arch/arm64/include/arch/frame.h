// The registers of an interrupted context and how system calls use them. x[]
// carries arguments, result and number (x[8]) on every architecture.
#pragma once
#include <stdbool.h>
#include <stdint.h>

// Assembly saves these fields in order, including all 32 Q registers.
struct frame {
    uint64_t x[31], usp, pc, psr, fpcr, fpsr, q[64], tls, pad;
};
#define CALL_SIZE 4 // a call rewound by this much executes again
#define SINGLE_STEP (1UL << 21) // SPSR.SS

#define FRAME_BEHIND 0 // bytes of a frame that lie behind the stack
static inline void frame_copy(struct frame *to, const struct frame *from) { *to = *from; }
static inline bool frame_kernel(const struct frame *f) { return (f->psr & 15) == 5; }
// f is zeroed. Kernel contexts start in fn on the stack below top.
static inline void frame_enter_kernel(struct frame *f, void (*fn)(void), void *top, bool interrupts)
{
    (void)top;
    f->pc = (uintptr_t)fn;
    f->psr = interrupts ? 0x345 : 0x3c5; // EL1h
}
static inline void frame_enter_user(struct frame *f, uintptr_t pc, uintptr_t sp)
{
    f->pc = pc;
    f->usp = sp;
    f->psr = 0; // EL0t
}

// The number and arguments as the program and its tracer see them.
static inline int frame_number(const struct frame *f) { return f->x[8]; }
static inline void frame_select(struct frame *f, int nr) { f->x[8] = (unsigned)nr; }
static inline void frame_reselect(struct frame *f, uint64_t x8) { f->x[8] = x8; }
static inline const uint64_t *frame_arguments(const struct frame *f) { return f->x; }
// Older calls that differ in one argument name the difference here.
enum call_form { FORM_PLAIN, FORM_MILLISECONDS, FORM_TIMEVAL, FORM_SECONDS, FORM_DUP2, FORM_ALARM };
static inline enum call_form call_form(const uint64_t *a) { return (void)a, FORM_PLAIN; }
// What a tracer sees while a system call is stopped: arm64 reports the
// direction in x7. frame_unmark returns what to keep for frame_skipped, the
// result of a call that the tracer skips.
#define MARK_SECCOMP 0
static inline uint64_t frame_mark(struct frame *f, bool exit)
{
    uint64_t old = f->x[7];
    f->x[7] = exit;
    return old;
}
static inline uint64_t frame_unmark(struct frame *f, uint64_t old, bool exit)
{
    (void)exit;
    f->x[7] = old;
    return old;
}
static inline uint64_t frame_skipped(const struct frame *f, uint64_t kept) { return (void)kept, f->x[0]; }
// The registers before the call, for a handler that replaces it. x0 still has
// the first argument.
static inline void frame_rollback(struct frame *f, int nr) { (void)f, (void)nr; }

// Why the exception was taken, encoded like ESR_EL1, and the address.
static inline uint64_t frame_syndrome(const struct frame *f, uint64_t *address)
{
    uint64_t esr;
    (void)f;
    asm volatile("mrs %0, esr_el1" : "=r"(esr));
    if (address)
        asm volatile("mrs %0, far_el1" : "=r"(*address));
    return esr;
}
