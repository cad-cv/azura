// The registers of an interrupted context and how system calls use them. x[]
// carries arguments, result and number (x[8]) on every architecture, here as a
// view that arch/x86_64/call.c makes at entry and takes back in call_settle.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void *memset(void *, int, size_t);

// The native registers live in x[] behind the view. entry.S knows this order.
enum { RDI = 9, RSI, RDX, R10, R8, R9, RAX, RBX, RCX, R11, R12, R13, R14, R15, RBP = 29, CALL_NR = 30 };
struct frame {
    uint64_t x[31], shown; // sp for panic_dump, which prints 32 values
    // FXSAVE wants 512 bytes and leaves the last 48 to software. They hold what
    // follows, so fpu_read and fpu_write in regset.c keep them apart.
    unsigned char fx[464];
    uint64_t tls, gs, pad; // FS and GS base
    uint64_t next;         // behind the SYSCALL instruction
    uint64_t form;         // FRAME_CALL while the view counts, then how to return
    uint64_t vector, error;
    uint64_t pc, cs, psr, usp, ss; // for IRETQ
};
enum { FRAME_PLAIN, FRAME_CALL, FRAME_SYSRET };
_Static_assert(sizeof(struct frame) == 816 && offsetof(struct frame, vector) == 760, "entry.S layout");
// What XSAVE stores of a program, on a multiple of 64. The part of fx above lives
// in the frame, only the rest is kept in this form, at the end of the pages
// that begin with the task's stack. The frame of a program is always on top
// of that stack. The CPU faults if zero[] is not zero.
struct xstate {
    unsigned char fx[512];   // x87 and SSE as FXSAVE has them, the last 48 bytes are free
    uint64_t parts, zero[7]; // bit 0 x87, 1 SSE, 2 AVX. Without its bit a part is as after reset
    unsigned char ymm[256];  // upper halves
};
_Static_assert(sizeof(struct xstate) == 832, "XSAVE layout");
#define FRAME_BEHIND sizeof(struct xstate) // the signal inbox leaves this much
#define UPPER (816 + 4 * 4096 - 832) // from the frame, checked in sigframe.c
static inline struct xstate *frame_upper(const struct frame *f) { return (struct xstate *)((uintptr_t)f + UPPER); }
static inline void frame_copy(struct frame *to, const struct frame *from)
{
    struct xstate *x = frame_upper(to);
    *to = *from;
    memset(&x->parts, 0, sizeof x->parts + sizeof x->zero);
    if (frame_upper(from)->parts)
        *x = *frame_upper(from);
}
#define CALL_SIZE 2 // a call rewound by this much executes again
#define SINGLE_STEP (1UL << 8) // RFLAGS.TF
#define RESUME_FLAG (1UL << 16)
#define USER_FLAGS 0x254dd5UL // that a program or tracer may change: status, TF, DF, NT, RF, AC and ID

#define KERNEL_CS 0x10
#define KERNEL_DS 0x18
#define USER_DS 0x2b
#define USER_CS 0x33

static inline bool frame_kernel(const struct frame *f) { return !(f->cs & 3); }
// f is zeroed. Kernel contexts start in fn on the stack below top.
static inline void frame_enter_kernel(struct frame *f, void (*fn)(void), void *top, bool interrupts)
{
    f->pc = (uintptr_t)fn;
    f->cs = KERNEL_CS;
    f->ss = KERNEL_DS;
    f->psr = interrupts ? 0x202 : 2;
    f->usp = ((uintptr_t)top & ~15UL) - 8; // as after a call
}
static inline void fpu_reset(struct frame *f)
{
    memset(f->fx, 0, sizeof f->fx);
    *(uint16_t *)f->fx = 0x37f; // x87 control word and MXCSR
    *(uint32_t *)(f->fx + 24) = 0x1f80;
    struct xstate *x = frame_upper(f); // without its bit nobody looks at ymm
    memset(&x->parts, 0, sizeof x->parts + sizeof x->zero);
}
static inline void frame_enter_user(struct frame *f, uintptr_t pc, uintptr_t sp)
{
    f->pc = pc;
    f->usp = sp;
    f->cs = USER_CS;
    f->ss = USER_DS;
    f->psr = 0x202;
    fpu_reset(f);
}

// The number and arguments as the program and its tracer see them.
static inline int frame_number(const struct frame *f) { return f->x[CALL_NR]; }
void frame_select(struct frame *f, int nr); // run this one, x[CALL_NR] stays
static inline void frame_reselect(struct frame *f, uint64_t x8) { f->x[8] = x8; }
static inline const uint64_t *frame_arguments(const struct frame *f) { return f->x + RDI; }
// Older calls that differ in one argument name the difference here.
enum call_form { FORM_PLAIN, FORM_MILLISECONDS, FORM_TIMEVAL, FORM_SECONDS, FORM_DUP2, FORM_ALARM };
static inline enum call_form call_form(const uint64_t *a) { return a[6]; }
// What a tracer sees while a system call is stopped: -ENOSYS as its result.
// frame_unmark returns what to keep for frame_skipped, the result of a call
// that the tracer skips.
#define MARK_SECCOMP 1
static inline uint64_t frame_mark(struct frame *f, bool exit)
{
    uint64_t old = f->x[0];
    if (!exit)
        f->x[0] = -ENOSYS;
    return old;
}
static inline uint64_t frame_unmark(struct frame *f, uint64_t old, bool exit)
{
    uint64_t result = f->x[0];
    if (!exit)
        f->x[0] = old;
    return result;
}
static inline uint64_t frame_skipped(const struct frame *f, uint64_t kept) { return (void)f, kept; }
// The registers before the call, for a handler that replaces it: its number is
// where the result would be. Sandboxes compare it with si_syscall.
static inline void frame_rollback(struct frame *f, int nr) { f->x[0] = nr; }

// arch/x86_64/call.c
void call_translate(struct frame *f, long nr); // fill the view
void call_settle(struct frame *f);             // from the view to the registers
void fpu_read(const struct frame *f, unsigned char *fx); // 512 bytes for a program
void fpu_write(struct frame *f, const unsigned char *fx);
void xstate_read(const struct frame *f, struct xstate *);
void xstate_write(struct frame *f, const struct xstate *);
extern unsigned cpu_avx; // 0 without it, 2 if XGETBV tells whether it is in use

// arch/x86_64/trap.c: why the exception was taken, encoded like ESR_EL1 of
// arm64, which the generic code decodes, and the address.
uint64_t frame_syndrome(const struct frame *f, uint64_t *address);
