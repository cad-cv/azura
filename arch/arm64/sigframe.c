// Arm64 Linux rt_sigframe construction and checked restoration.
// The unwinder's FP/LR record sits above the signal frame on a descending stack.
#include <kernel/vdso.h>
#include <kernel/signal.h>

#define ONSTACK 0x08000000
#define NODEFER 0x40000000
#define RESETHAND 0x80000000
#define RESTORER 0x04000000 // SA_RESTORER
#define FPSIMD 0x46508001
struct fpsimd {
    uint32_t magic, size, fpsr, fpcr;
    uint64_t q[64];
};
struct context {
    uint64_t flags, link;
    struct altstack stack;
    uint64_t mask[16], pad;
    uint64_t fault, regs[31], sp, pc, psr;
    _Alignas(16) struct fpsimd fp;
    uint64_t end;
    char reserved[4096 - sizeof(struct fpsimd) - 8];
};
struct delivery {
    struct siginfo info;
    struct context uc;
    uint64_t record[2];
};
_Static_assert(sizeof(struct siginfo) == 128 && offsetof(struct context, fault) == 176 &&
    offsetof(struct context, fp) == 464 && sizeof(struct fpsimd) == 0x210 &&
    sizeof(struct delivery) == SIGNAL_FRAME, "arm64 signal ABI");

uintptr_t signal_stack(struct task *t, int sig)
{
    uintptr_t top = t->saved->usp;
    bool alt = altstack_active(t);
    if (!alt && (t->proc->actions[sig].flags & ONSTACK) && t->alt.size) {
        alt = true;
        top = t->alt.sp + t->alt.size;
    }
    uintptr_t sp = (top & ~15UL) - sizeof(struct delivery);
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
    struct delivery d = {0};
    d.info = *info;
    d.record[0] = f->x[29];
    d.record[1] = f->x[30];
    struct context *c = &d.uc;
    c->stack = altstack_state(t);
    c->mask[0] = t->temporary ? t->oldmask : t->sigmask;
    if (info->code > 0 && sig != 17)
        c->fault = info->addr;
    memcpy(c->regs, f->x, sizeof c->regs);
    c->sp = f->usp;
    c->pc = f->pc;
    c->psr = f->psr;
    c->fp.magic = FPSIMD;
    c->fp.size = sizeof c->fp;
    c->fp.fpsr = f->fpsr;
    c->fp.fpcr = f->fpcr;
    memcpy(c->fp.q, f->q, sizeof f->q);
    if (copy_to_user(&t->proc->mm->space, sp, &d, sizeof d))
        return false;
    t->temporary = false;
    t->sigmask |= a->mask & BLOCKABLE;
    if (!(a->flags & NODEFER))
        t->sigmask |= BIT_SIG(sig);
    f->usp = sp;
    f->pc = a->handler;
    f->x[0] = sig;
    if (a->flags & 4) {
        f->x[1] = sp;
        f->x[2] = sp + offsetof(struct delivery, uc);
    }
    f->x[29] = sp + offsetof(struct delivery, record);
    f->x[30] = a->flags & RESTORER ? a->restorer : t->proc->mm->vdso + VDSO_SIGRETURN + 4;
    if (a->flags & RESETHAND)
        a->handler = 0;
    return true;
}

void sigreturn(struct task *t)
{
    struct frame *f = t->saved;
    struct context c;
    if (!(f->usp & 15) && copy_from_user(&t->proc->mm->space, &c, f->usp + 128, sizeof c) && t->cold) {
        f->x[0] = -EFAULT; // the call starts over
        return;
    }
    if ((f->usp & 15) || f->usp >= USER_TOP ||
        copy_from_user(&t->proc->mm->space, &c, f->usp + 128, sizeof c) ||
        c.fp.magic != FPSIMD || c.fp.size != sizeof c.fp || c.end ||
        (unsigned)c.stack.flags > 2) {
        task_exit(t, -11);
        return;
    }
    t->sigmask = c.mask[0] & BLOCKABLE;
    t->alt = c.stack.flags == 2 ? (struct altstack){0} : c.stack;
    memcpy(f->x, c.regs, sizeof f->x);
    f->usp = c.sp;
    f->pc = c.pc;
    f->psr = c.psr & 0xf0000000UL; // NZCV only, EL0t, interrupts enabled
    f->fpsr = c.fp.fpsr;
    f->fpcr = c.fp.fpcr;
    memcpy(f->q, c.fp.q, sizeof f->q);
}
