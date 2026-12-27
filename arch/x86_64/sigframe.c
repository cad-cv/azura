// x86_64 Linux rt_sigframe construction and checked restoration. The handler
// returns through SA_RESTORER, or the vDSO, whose address is on top.
#include <kernel/vdso.h>
#include <kernel/signal.h>
#include <arch/abi.h>

#define ONSTACK 0x08000000
#define NODEFER 0x40000000
#define RESETHAND 0x80000000
#define RESTORER 0x04000000 // SA_RESTORER
#define RED_ZONE 128
struct context {
    uint64_t flags, link;
    struct altstack stack;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15, rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip, rflags;
    uint16_t cs, gs, fs, ss;
    uint64_t error, trap, oldmask, cr2, fpstate, reserved[8];
    uint64_t mask;
};
struct delivery {
    uint64_t back;
    struct context uc;
    struct siginfo info;
    struct xstate fpu;
    uint32_t magic, pad; // XSTATE_END
};
// In the free bytes of fpu.fx: that more than FXSAVE's 512 bytes follow.
#define XSTATE_MAGIC 0x46505853
#define XSTATE_END 0x46505845
#define SOFTWARE 464
struct extended { uint32_t magic, size; uint64_t parts; uint32_t state, pad[7];
};

_Static_assert(STACK_PAGES *PAGE_SIZE - sizeof(struct frame) + UPPER + sizeof(struct xstate) == TASK_PAGES * PAGE_SIZE,
               "frame_upper");
_Static_assert(SOFTWARE + sizeof(struct extended) == 512, "sw_reserved");
_Static_assert(sizeof(struct context) == 304 && offsetof(struct context, fpstate) == 224 &&
    offsetof(struct context, mask) == 296 && sizeof(struct delivery) <= SIGNAL_FRAME &&
    offsetof(struct delivery, fpu) % 64 == 56, "x86_64 signal ABI");
// On entry the stack pointer is 8 above a multiple of 64, so 8 below one of 16
// as after a call. The XSAVE area then lies on one of 64.
_Static_assert(sizeof(struct delivery) == SIGNAL_FRAME, "for stack_ready");

uintptr_t signal_stack(struct task *t, int sig)
{
    uintptr_t top = t->saved->usp - RED_ZONE;
    bool alt = altstack_active(t);
    if (!alt && (t->proc->actions[sig].flags & ONSTACK) && t->alt.size) {
        alt = true;
        top = t->alt.sp + t->alt.size;
    }
    uintptr_t sp = ((top - sizeof(struct delivery) - 8) & ~63UL) + 8;
    return top > USER_TOP || sp >= USER_TOP || (alt && sp < t->alt.sp) ? 0 : sp;
}

bool signal_frame(struct task *t, struct siginfo *info)
{
    int sig = info->signo;
    struct signal_action *a = &t->proc->actions[sig];
    struct frame *f = t->saved;
    uintptr_t sp = signal_stack(t, sig);
    if (!sp)
        return false;
    call_settle(f);
    struct delivery d = {.back = a->flags & RESTORER ? a->restorer : t->proc->mm->vdso + VDSO_SIGRETURN + 4,
                         .info = *info};
    struct context *c = &d.uc;
    c->flags = 6; // UC_SIGCONTEXT_SS and UC_STRICT_RESTORE_SS
    c->stack = altstack_state(t);
    c->mask = t->temporary ? t->oldmask : t->sigmask;
    const uint64_t *x = f->x;
    c->r8 = x[R8], c->r9 = x[R9], c->r10 = x[R10], c->r11 = x[R11];
    c->r12 = x[R12], c->r13 = x[R13], c->r14 = x[R14], c->r15 = x[R15];
    c->rdi = x[RDI], c->rsi = x[RSI], c->rdx = x[RDX], c->rcx = x[RCX];
    c->rax = x[RAX], c->rbx = x[RBX], c->rbp = x[RBP];
    if (f->form == FRAME_SYSRET) // what SYSRET would leave there
        c->rcx = f->pc, c->r11 = f->psr;
    c->rsp = f->usp;
    c->rip = f->pc;
    c->rflags = f->psr;
    c->cs = USER_CS;
    c->ss = USER_DS;
    c->oldmask = c->mask;
    if (f->vector < 32) {
        c->trap = f->vector;
        c->error = f->error;
        c->cr2 = f->vector == 14 ? info->addr : 0;
    }
    c->fpstate = sp + offsetof(struct delivery, fpu);
    xstate_read(f, &d.fpu);
    if (cpu_avx) {
        struct extended e = {XSTATE_MAGIC, sizeof d.fpu + 4, 7, sizeof d.fpu, {0}};
        memcpy(d.fpu.fx + SOFTWARE, &e, sizeof e);
        d.magic = XSTATE_END;
        c->flags |= 1; // UC_FP_XSTATE
    }
    if (copy_to_user(&t->proc->mm->space, sp, &d, sizeof d))
        return false;
    t->temporary = false;
    t->sigmask |= a->mask & BLOCKABLE;
    if (!(a->flags & NODEFER))
        t->sigmask |= BIT_SIG(sig);
    f->form = FRAME_PLAIN;
    f->vector = 0x100; // the fault is told
    f->usp = sp;
    f->pc = a->handler;
    f->psr &= ~(0x400UL | SINGLE_STEP | RESUME_FLAG); // direction forward
    f->x[RAX] = 0;
    f->x[RDI] = sig;
    f->x[RSI] = sp + offsetof(struct delivery, info);
    f->x[RDX] = sp + offsetof(struct delivery, uc);
    fpu_reset(f); // a handler starts with a clean FPU
    if (a->flags & RESETHAND)
        a->handler = 0;
    return true;
}

// Upper halves are only there if the program left both marks alone.
static int import_fpu(struct space *s, uintptr_t from, struct xstate *x)
{
    struct extended e;
    uint32_t end;
    if (copy_from_user(s, x->fx, from, sizeof x->fx))
        return -EFAULT;
    memcpy(&e, x->fx + SOFTWARE, sizeof e);
    x->parts = 0;
    if (!cpu_avx || e.magic != XSTATE_MAGIC || e.state != sizeof *x || e.size != sizeof *x + 4)
        return 0;
    if (copy_from_user(s, &end, from + sizeof *x, sizeof end))
        return -EFAULT;
    return end == XSTATE_END ? copy_from_user(s, x->fx + 512, from + 512, sizeof *x - 512) : 0;
}

void sigreturn(struct task *t)
{
    struct frame *f = t->saved;
    struct context c;
    struct xstate fpu;
    struct space *s = &t->proc->mm->space;
    if (copy_from_user(s, &c, f->usp, sizeof c) || (c.fpstate && import_fpu(s, c.fpstate, &fpu))) {
        if (t->cold)
            f->x[0] = -EFAULT; // the call starts over
        else
            task_exit(t, -11);
        return;
    }
    if ((unsigned)c.stack.flags > 2 || c.fpstate % 16) {
        task_exit(t, -11);
        return;
    }
    t->sigmask = c.mask & BLOCKABLE;
    t->alt = c.stack.flags == 2 ? (struct altstack){0} : c.stack;
    uint64_t *x = f->x;
    x[R8] = c.r8, x[R9] = c.r9, x[R10] = c.r10, x[R11] = c.r11;
    x[R12] = c.r12, x[R13] = c.r13, x[R14] = c.r14, x[R15] = c.r15;
    x[RDI] = c.rdi, x[RSI] = c.rsi, x[RDX] = c.rdx, x[RCX] = c.rcx;
    x[RAX] = c.rax, x[RBX] = c.rbx, x[RBP] = c.rbp;
    f->usp = c.rsp;
    f->pc = c.rip;
    f->psr = (c.rflags & USER_FLAGS) | 0x202;
    f->form = FRAME_PLAIN;
    f->x[0] = 0; // no result, the registers are the program's
    if (c.fpstate)
        xstate_write(f, &fpu);
    else
        fpu_reset(f);
}
