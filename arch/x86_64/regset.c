// Registers of a stopped thread as struct user_regs_struct and struct user.
// regset_call serves PTRACE_GETREGSET and PTRACE_SETREGSET, ptrace_arch the
// requests that only x86_64 has.
#include <kernel/vfs.h>

#define PRSTATUS 1
#define PRFPREG 2
#define XSTATE 0x202
#define DEBUG_REGS 848 // offset of u_debugreg in struct user
#define USER_SIZE 912

struct general {
    uint64_t r15, r14, r13, r12, rbp, rbx, r11, r10, r9, r8, rax, rcx, rdx, rsi, rdi, orig_rax, rip, cs, rflags,
        rsp, ss, fs_base, gs_base, ds, es, fs, gs;
};
_Static_assert(sizeof(struct general) == 216, "user_regs_struct");

static void load(struct task *t, struct general *g)
{
    const struct frame *f = t->saved;
    const uint64_t *x = f->x;
    bool call = f->form == FRAME_CALL;
    *g = (struct general){
        .r15 = x[R15], .r14 = x[R14], .r13 = x[R13], .r12 = x[R12], .rbp = x[RBP], .rbx = x[RBX],
        .r11 = call ? f->psr & ~SINGLE_STEP : x[R11], .r10 = x[R10], .r9 = x[R9], .r8 = x[R8],
        .rax = call ? x[0] : x[RAX], .rcx = call ? f->next : x[RCX], .rdx = x[RDX], .rsi = x[RSI], .rdi = x[RDI],
        .orig_rax = t->trace.phase || t->trace.kind == STOP_EXIT ? (uint64_t)(long)t->trace.nr :
                    call ? x[CALL_NR] : ~0UL,
        .rip = f->pc, .cs = USER_CS, .rflags = f->psr & ~SINGLE_STEP, .rsp = f->usp, .ss = USER_DS,
        .fs_base = f->tls, .gs_base = f->gs};
}

static long store(struct task *t, const struct general *g)
{
    struct frame *f = t->saved;
    uint64_t *x = f->x;
    if (g->cs != USER_CS || g->ss != USER_DS || g->fs_base >= USER_TOP || g->gs_base >= USER_TOP)
        return -EIO;
    x[R15] = g->r15, x[R14] = g->r14, x[R13] = g->r13, x[R12] = g->r12, x[RBP] = g->rbp, x[RBX] = g->rbx;
    x[R11] = g->r11, x[R10] = g->r10, x[R9] = g->r9, x[R8] = g->r8, x[RCX] = g->rcx, x[RDX] = g->rdx;
    x[RSI] = g->rsi, x[RDI] = g->rdi;
    // In a stopped call the result is still in the view.
    if (f->form == FRAME_CALL)
        x[0] = g->rax;
    else
        x[RAX] = g->rax;
    f->pc = g->rip;
    f->usp = g->rsp;
    f->psr = (g->rflags & USER_FLAGS & ~SINGLE_STEP) | (f->psr & SINGLE_STEP) | 0x202;
    f->tls = g->fs_base;
    f->gs = g->gs_base;
    t->trace.nr = g->orig_rax;
    return 0;
}

void fpu_read(const struct frame *f, unsigned char *fx)
{
    memcpy(fx, f->fx, sizeof f->fx);
    memset(fx + sizeof f->fx, 0, 512 - sizeof f->fx);
}

// The CPU faults on reserved bits of MXCSR.
void fpu_write(struct frame *f, const unsigned char *fx)
{
    memcpy(f->fx, fx, sizeof f->fx);
    *(uint32_t *)(f->fx + 24) &= 0xffff;
}

// Both together as one XSAVE area. The upper halves count only with their bit.
void xstate_read(const struct frame *f, struct xstate *x)
{
    memset(x, 0, sizeof *x);
    if (frame_upper(f)->parts & 4)
        *x = *frame_upper(f);
    fpu_read(f, x->fx);
    x->parts |= 3;
}

void xstate_write(struct frame *f, const struct xstate *x)
{
    fpu_reset(f);
    fpu_write(f, x->fx);
    struct xstate *upper = frame_upper(f);
    if (!cpu_avx || !(x->parts & 4))
        return;
    upper->parts = 4;
    *(uint32_t *)(upper->fx + 24) = 0x1f80; // XRSTOR loads it, only to be replaced
    memcpy(upper->ymm, x->ymm, sizeof x->ymm);
}

// DR0 to DR3 lie in hw[0][0..3], DR6 and DR7 behind them.
static struct hw_point *debug_slot(struct task *t, unsigned i)
{
    return i < 4 ? &t->trace.hw[0][i] : i == 6 ? &t->trace.hw[0][4] : i == 7 ? &t->trace.hw[0][5] : NULL;
}

static long set_debug(struct task *t, unsigned i, uint64_t v)
{
    struct hw_point *p = debug_slot(t, i);
    if (!p || (i < 4 && v >= USER_TOP))
        return -EINVAL;
    if (i == 7) {
        for (unsigned n = 0; n < 4; n++) {
            unsigned kind = v >> (16 + 4 * n) & 3, len = v >> (18 + 4 * n) & 3;
            // No I/O breakpoints, and executing one covers a single byte.
            if ((v >> 2 * n & 3) && (kind == 2 || (!kind && len)))
                return -EINVAL;
        }
        v &= 0xffff03ff; // never GD
        t->trace.hardware = v & 0xff;
    }
    p->addr = v;
    return 0;
}

long regset_call(struct task *caller, struct task *t, unsigned type, uintptr_t vec, bool write)
{
    static union { struct general general; unsigned char fx[512]; struct xstate all; } r;
    struct space *s = &caller->proc->mm->space;
    struct { uintptr_t base; size_t len; } v;
    if (copy_from_user(s, &v, vec, sizeof v))
        return -EFAULT;
    memset(&r, 0, sizeof r);
    size_t size, unit = 8;
    if (type == PRSTATUS) {
        size = sizeof r.general;
        load(t, &r.general);
    } else if (type == PRFPREG) {
        size = sizeof r.fx;
        fpu_read(t->saved, r.fx);
    } else if (type == XSTATE && cpu_avx) {
        size = sizeof r.all;
        xstate_read(t->saved, &r.all);
        *(uint64_t *)(r.fx + 464) = 7; // XCR0, for debuggers
    } else
        return -EINVAL;
    if (v.len % unit)
        return -EINVAL;
    if (v.len > size)
        v.len = size;
    if (write) {
        if (copy_from_user(s, &r, v.base, v.len))
            return -EFAULT;
        if (type == PRFPREG)
            fpu_write(t->saved, r.fx);
        else if (type == XSTATE)
            xstate_write(t->saved, &r.all);
        else if (store(t, &r.general))
            return -EIO;
    } else if (copy_to_user(s, v.base, &r, v.len))
        return -EFAULT;
    return copy_to_user(s, vec + 8, &v.len, sizeof v.len);
}

long ptrace_arch(struct task *p, struct task *t, unsigned request, uintptr_t addr, uintptr_t data)
{
    struct space *s = &p->proc->mm->space;
    struct general g;
    unsigned char fx[512];
    unsigned slot = (addr - DEBUG_REGS) / 8;
    switch (request) {
    case 3: case 6: // PEEKUSER and POKEUSER, a word of struct user
        if (addr % 8 || addr >= USER_SIZE)
            return -EIO;
        load(t, &g);
        uint64_t word = 0;
        if (request == 6) {
            if (addr < sizeof g) {
                ((uint64_t *)&g)[addr / 8] = data;
                return store(t, &g);
            }
            return addr >= DEBUG_REGS ? set_debug(t, slot, data) : -EIO;
        }
        if (addr < sizeof g)
            word = ((uint64_t *)&g)[addr / 8];
        else if (addr >= DEBUG_REGS && debug_slot(t, slot))
            word = debug_slot(t, slot)->addr;
        return copy_to_user(s, data, &word, 8);
    case 12: // GETREGS
        load(t, &g);
        return copy_to_user(s, data, &g, sizeof g);
    case 13:
        return copy_from_user(s, &g, data, sizeof g) ? -EFAULT : store(t, &g);
    case 14: // GETFPREGS
        fpu_read(t->saved, fx);
        return copy_to_user(s, data, fx, sizeof fx);
    case 15:
        if (copy_from_user(s, fx, data, sizeof fx))
            return -EFAULT;
        fpu_write(t->saved, fx);
        return 0;
    default:
        return -EIO;
    }
}
