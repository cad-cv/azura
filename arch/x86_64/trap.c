// C side of entry.S. frame_syndrome tells generic code about an exception in
// the encoding of arm64's ESR_EL1. user_prepare is the last step before user
// space, trap_fatal reports what the kernel itself ran into.
#include <kernel/fast.h>
#include <kernel/smp.h>
#include <kernel/boot.h>
#include "boot.h"

#define CALL_VECTOR 0x100
#define LENGTH (1UL << 25) // as arm64 sets it for every instruction of ours
#define SYNDROME(ec, iss) ((uint64_t)(ec) << 26 | LENGTH | (iss))
static uint64_t debug_status(const struct frame *f, uint64_t *address);

static uint64_t fault_address(void)
{
    uint64_t v;
    asm volatile("mov %%cr2, %0" : "=r"(v));
    return v;
}

// SIGFPE codes: bit 5 integer division, else the exception bits of arm64.
static unsigned arithmetic(const struct frame *f)
{
    if (f->vector != 16 && f->vector != 19)
        return 32;
    uint32_t mxcsr = *(const uint32_t *)(f->fx + 24);
    uint16_t control = *(const uint16_t *)f->fx, status = *(const uint16_t *)(f->fx + 2);
    unsigned e = f->vector == 19 ? mxcsr & ~(mxcsr >> 7) & 63 : status & ~control & 63;
    // Invalid, denormal, divide, overflow, underflow, precision
    return e & 1 ? 1 : e & 4 ? 2 : e & 8 ? 4 : e & 18 ? 8 : 16;
}

uint64_t frame_syndrome(const struct frame *f, uint64_t *address)
{
    bool own = frame_kernel(f);
    if (address)
        *address = f->vector == 14 ? fault_address() : 0;
    switch (f->vector) {
    case CALL_VECTOR: return SYNDROME(0x15, 0);
    case 14: { // bit 0 present, 1 write, 4 fetch
        unsigned cause = f->error & 1 ? 0xf : 7; // permission or translation, level 3
        return SYNDROME((f->error & 16 ? 0x20 : 0x24) + own, cause | (f->error & 2 ? 64 : 0));
    }
    case 0: case 16: case 19: return SYNDROME(0x2c, arithmetic(f));
    case 1: return debug_status(f, address);
    case 3: return SYNDROME(0x3c, 3);
    case 17: return SYNDROME(0x24 + own, 0x21); // alignment check, without an address
    case 4: case 5: case 9 ... 13: case 21: // a segment error without an address
        return SYNDROME(0x24 + own, 0);
    default: return 0;
    }
}

// Tell steps from breakpoints and keep DR6 for the tracer.
static uint64_t debug_status(const struct frame *f, uint64_t *address)
{
    uint64_t status;
    asm volatile("mov %%dr6, %0" : "=r"(status));
    struct task *t = this_cpu()->current;
    if (t && !frame_kernel(f))
        t->trace.hw[0][4].addr = status & 0xe00f;
    if (!(status & 15))
        return SYNDROME(0x32, 0x22);
    unsigned i = __builtin_ctzl(status);
    uint64_t control, where = f->pc;
    asm volatile("mov %%dr7, %0" : "=r"(control));
    if (!(control >> (16 + 4 * i) & 3))
        ((struct frame *)f)->psr |= RESUME_FLAG; // executing it again would trap again
    if (address)
        *address = where;
    return SYNDROME(0x30, 0x22);
}

// A sleeper that was woken goes back to its SYSCALL instruction to run it
// again. If something gets there first, a signal may still end the call and
// store a result in the view, so the frame has to be that of a call.
static void trap_rewound(struct frame *f)
{
    struct task *t = this_cpu()->current;
    if (!t || t->sleeping == NONE)
        return;
    f->form = FRAME_CALL;
    f->next = f->pc + CALL_SIZE;
    call_translate(f, (int)f->x[RAX]);
}

// 1 for an interrupt, the kind of cpu_enter.
unsigned trap_note(struct frame *f)
{
    this_cpu()->retry = false; // that was a system call
    trap_rewound(f);
    if (f->vector < 32)
        return 0;
    intc_note(f->vector);
    return 1;
}

// arch_prctl(ARCH_SET_FS), once in every program. The register is still that of
// user space, detach would save it.
static bool thread_pointer(struct frame *f)
{
    struct task *t = this_cpu()->current;
    if (f->x[CALL_NR] != 158 || f->x[0] != 0x1002 || f->x[1] >= USER_TOP || !t || !fast_plain(t, 0))
        return false;
    asm volatile("wrfsbase %0" :: "r"(f->x[1]));
    f->x[0] = 0;
    return true;
}

bool syscall_quick(struct frame *f)
{
    f->form = FRAME_CALL;
    call_translate(f, (int)f->x[RAX]);
    return fast_call(f) || thread_pointer(f);
}

static uint64_t canonical(uint64_t v)
{
    return (int64_t)(v << 16) >> 16;
}

// IRETQ, WRFSBASE and FXRSTOR must not fault in the kernel.
uint64_t user_prepare(struct frame *f)
{
    call_settle(f);
    f->pc = canonical(f->pc);
    f->usp = canonical(f->usp);
    f->tls = canonical(f->tls);
    f->gs = canonical(f->gs);
    if (f->pc >= USER_TOP)
        f->form = FRAME_PLAIN; // SYSRET may fault with the stack of the program
    this_cpu()->arch.tss.rsp0 = (uintptr_t)(f + 1);
    if (irq_noted())
        gic_sgi(this_cpu()->id); // evicted before it was served, so come back at once
    return user_cr3();
}

// The view and the pointers that panic_dump follows.
static void present(struct frame *f)
{
    f->shown = f->usp;
    f->x[30] = f->pc;
}

_Noreturn void trap_fatal(struct frame *f)
{
    present(f);
    panic_dump(f->vector == 2 ? "NMI" : f->vector == 8 ? "double fault" : f->vector == 18 ? "machine check" :
               "unhandled synchronous exception", f->x);
}

_Noreturn void panic_frame(struct frame *f, const char *reason)
{
    present(f);
    panic_dump(reason, f->x);
}

struct panic_state panic_state(const uint64_t *regs)
{
    const struct frame *f = (const struct frame *)regs;
    struct panic_state s = {.elr = f->pc};
    s.esr = frame_syndrome(f, &s.far);
    return s;
}
