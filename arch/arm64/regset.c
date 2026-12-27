// Register sets of a stopped thread in the Linux arm64 core dump layout.
// regset_call serves PTRACE_GETREGSET and PTRACE_SETREGSET.
#include <kernel/vfs.h>

#define PRSTATUS 1
#define PRFPREG 2
#define ARM_TLS 0x401
#define HW_BREAK 0x402
#define HW_WATCH 0x403
#define SYSTEM_CALL 0x404
#define NZCV 0xf0000000UL

struct general { uint64_t x[31], sp, pc, psr; };
struct vector_state { uint64_t q[64]; unsigned fpsr, fpcr, pad[2]; };
struct hardware { unsigned info, pad; struct { uint64_t addr; unsigned ctrl, pad; } regs[MAX_HW]; };
union registers {
    struct general general;
    struct vector_state vector;
    struct hardware hardware;
    uint64_t tls;
    int nr;
};

static long set_hardware(struct task *t, struct hardware *h, size_t len, bool watch)
{
    struct hw_point next[HW_USED];
    memcpy(next, t->trace.hw[watch], sizeof next);
    unsigned count = len < 8 ? 0 : (len - 8) / 16;
    for (unsigned i = 0; i < count; i++) {
        unsigned ctrl = h->regs[i].ctrl, bytes = ctrl >> 5 & 255;
        uint64_t addr = h->regs[i].addr;
        if (i >= debug_count(watch)) {
            if (addr || (ctrl & 1))
                return -ENOSPC;
            continue;
        }
        if (ctrl & 1) {
            // A breakpoint covers one instruction, a watchpoint adjacent bytes.
            unsigned run = bytes ? bytes >> __builtin_ctz(bytes) : 0;
            if (addr >= USER_TOP || !bytes || (run & (run + 1)) ||
                (watch ? !(ctrl & 0x18) || (addr & 3) : bytes != 15 || (addr & 3)))
                return -EINVAL;
        }
        next[i] = (struct hw_point){addr, ctrl & 0x1ff9};
    }
    memcpy(t->trace.hw[watch], next, sizeof next);
    t->trace.hardware = false;
    for (unsigned i = 0; i < HW_USED; i++)
        t->trace.hardware |= (t->trace.hw[0][i].ctrl | t->trace.hw[1][i].ctrl) & 1;
    return 0;
}

static long store(struct task *t, unsigned type, union registers *r, size_t len)
{
    struct frame *f = t->saved;
    switch (type) {
    case PRSTATUS:
        if (r->general.psr & 0x3df) // EL0t with interrupts enabled
            return -EINVAL;
        memcpy(f->x, r->general.x, sizeof f->x);
        f->usp = r->general.sp;
        f->pc = r->general.pc;
        f->psr = (r->general.psr & NZCV) | (f->psr & SINGLE_STEP);
        return 0;
    case PRFPREG:
        memcpy(f->q, r->vector.q, sizeof f->q);
        f->fpsr = r->vector.fpsr;
        f->fpcr = r->vector.fpcr;
        return 0;
    case ARM_TLS:
        f->tls = r->tls;
        return 0;
    case SYSTEM_CALL:
        t->trace.nr = r->nr;
        return 0;
    default:
        return set_hardware(t, &r->hardware, len, type == HW_WATCH);
    }
}

long regset_call(struct task *caller, struct task *t, unsigned type, uintptr_t vec, bool write)
{
    static union registers r;
    struct space *s = &caller->proc->mm->space;
    struct frame *f = t->saved;
    struct { uintptr_t base; size_t len; } v;
    if (copy_from_user(s, &v, vec, sizeof v))
        return -EFAULT;
    memset(&r, 0, sizeof r);
    size_t size, unit = 8;
    switch (type) {
    case PRSTATUS:
        size = sizeof r.general;
        memcpy(r.general.x, f->x, sizeof f->x);
        r.general.sp = f->usp;
        r.general.pc = f->pc;
        r.general.psr = f->psr & ~SINGLE_STEP;
        break;
    case PRFPREG:
        size = sizeof r.vector;
        unit = 4;
        memcpy(r.vector.q, f->q, sizeof f->q);
        r.vector.fpsr = f->fpsr;
        r.vector.fpcr = f->fpcr;
        break;
    case ARM_TLS:
        size = sizeof r.tls;
        r.tls = f->tls;
        break;
    case HW_BREAK: case HW_WATCH: {
        bool watch = type == HW_WATCH;
        size = sizeof r.hardware;
        unit = 4;
        r.hardware.info = 6 << 8 | debug_count(watch); // ARMv8.0 debug architecture
        for (unsigned i = 0; i < HW_USED; i++) {
            r.hardware.regs[i].addr = t->trace.hw[watch][i].addr;
            r.hardware.regs[i].ctrl = t->trace.hw[watch][i].ctrl;
        }
        break;
    }
    case SYSTEM_CALL:
        size = unit = sizeof r.nr;
        r.nr = t->trace.phase || t->trace.kind == STOP_EXIT ? t->trace.nr : -1;
        break;
    default:
        return -EINVAL;
    }
    if (v.len % unit)
        return -EINVAL;
    if (v.len > size)
        v.len = size;
    if (write) {
        if (copy_from_user(s, &r, v.base, v.len))
            return -EFAULT;
        long err = store(t, type, &r, v.len);
        if (err)
            return err;
    } else if (copy_to_user(s, v.base, &r, v.len))
        return -EFAULT;
    return copy_to_user(s, vec + 8, &v.len, sizeof v.len);
}

// arm64 has none of the older requests for registers.
long ptrace_arch(struct task *p, struct task *t, unsigned request, uintptr_t addr, uintptr_t data)
{
    (void)p, (void)t, (void)request, (void)addr, (void)data;
    return -EIO;
}
