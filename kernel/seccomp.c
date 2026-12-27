// System call filters: strict mode and verified classic BPF programs.
// seccomp_check runs a thread's chain before each call, seccomp_call installs.
#include <kernel/sysno.h>
#include <kernel/ns.h>
#include <kernel/signal.h>
#include <kernel/boot.h>
#include <kernel/smp.h>

#define MAX_PROGRAM 4096
#define MAX_PATH 32768 // instructions of a whole chain, four extra per filter
#define TSYNC 1
#define LOG 2
#define SPEC_ALLOW 4
#define TSYNC_ESRCH 16
#define KILL_PROCESS 0x80000000u
#define KILL_THREAD 0
#define TRAP 0x30000u
#define ERRNO 0x50000u
#define NOTIFY 0x7fc00000u
#define TRACE 0x7ff00000u
#define LOGGED 0x7ffc0000u
#define ALLOW 0x7fff0000u

struct insn { uint16_t code; uint8_t yes, no; uint32_t k; };
struct filter {
    struct filter *prev; // older filter, owned through one reference
    unsigned refs, len, path;
    bool log;
    struct insn code[];
};
struct call { int nr; unsigned arch; uint64_t pc, args[6]; };

void filter_get(struct filter *f)
{
    if (f)
        f->refs++;
}

void filter_put(struct filter *f)
{
    while (f && !--f->refs) {
        struct filter *prev = f->prev;
        kfree(f);
        f = prev;
    }
}

unsigned filter_count(struct task *t)
{
    unsigned n = 0;
    for (struct filter *f = t->trace.filter; f; f = f->prev)
        n++;
    return n;
}

// The subset Linux accepts for seccomp. Jumps only go forward and stay inside,
// so every program ends. Scratch words must be written before they are read.
static bool valid(struct insn *p, unsigned len)
{
    uint16_t *seen = kmalloc(len * sizeof *seen); // words initialized on every path
    if (!seen)
        return false;
    memset(seen, 0xff, len * sizeof *seen);
    uint16_t memory = 0;
    bool ok = true;
    for (unsigned i = 0; ok && i < len; i++) {
        struct insn *in = p + i;
        unsigned left = len - i - 1;
        memory &= seen[i];
        switch (in->code) {
        case 0x20: ok = in->k < sizeof(struct call) && !(in->k & 3); break; // ld [k]
        case 0x34: ok = in->k; break;                                      // div
        case 0x64: case 0x74: ok = in->k < 32; break;                      // lsh, rsh
        case 0x60: case 0x61: ok = in->k < 16 && (memory >> in->k & 1); break; // ld, ldx M[k]
        case 0x02: case 0x03:                                              // st, stx
            ok = in->k < 16;
            if (ok)
                memory |= 1u << in->k;
            break;
        case 0x05: // ja
            ok = in->k < left;
            if (ok)
                seen[i + 1 + in->k] &= memory;
            memory = 0xffff;
            break;
        case 0x15: case 0x1d: case 0x25: case 0x2d: case 0x35: case 0x3d: case 0x45: case 0x4d:
            ok = in->yes < left && in->no < left;
            if (ok) {
                seen[i + 1 + in->yes] &= memory;
                seen[i + 1 + in->no] &= memory;
            }
            memory = 0xffff;
            break;
        case 0x06: case 0x16: // ret k, ret a
            memory = 0xffff;
            break;
        case 0x80: case 0x81: case 0x00: case 0x01: // ld and ldx, len or immediate
        case 0x04: case 0x0c: case 0x14: case 0x1c: case 0x24: case 0x2c: case 0x3c:
        case 0x44: case 0x4c: case 0x54: case 0x5c: case 0x6c: case 0x7c: case 0x84: case 0xa4: case 0xac:
        case 0x07: case 0x87: // tax, txa
            break;
        default:
            ok = false;
        }
    }
    kfree(seen);
    return ok && (p[len - 1].code == 0x06 || p[len - 1].code == 0x16);
}

static unsigned run(const struct insn *p, const struct call *data)
{
    unsigned a = 0, x = 0, memory[16];
    for (;; p++) {
        unsigned k = p->code & 8 ? x : p->k;
        bool jump;
        switch (p->code) {
        case 0x20: a = ((const unsigned *)data)[p->k / 4]; continue;
        case 0x80: a = sizeof *data; continue;
        case 0x81: x = sizeof *data; continue;
        case 0x00: a = p->k; continue;
        case 0x01: x = p->k; continue;
        case 0x60: a = memory[p->k]; continue;
        case 0x61: x = memory[p->k]; continue;
        case 0x02: memory[p->k] = a; continue;
        case 0x03: memory[p->k] = x; continue;
        case 0x04: case 0x0c: a += k; continue;
        case 0x14: case 0x1c: a -= k; continue;
        case 0x24: case 0x2c: a *= k; continue;
        case 0x34: case 0x3c:
            if (!k)
                return 0;
            a /= k;
            continue;
        case 0x44: case 0x4c: a |= k; continue;
        case 0x54: case 0x5c: a &= k; continue;
        case 0x64: case 0x6c: a <<= k & 31; continue;
        case 0x74: case 0x7c: a >>= k & 31; continue;
        case 0x84: a = -a; continue;
        case 0xa4: case 0xac: a ^= k; continue;
        case 0x07: x = a; continue;
        case 0x87: a = x; continue;
        case 0x05: p += p->k; continue;
        case 0x15: case 0x1d: jump = a == k; break;
        case 0x25: case 0x2d: jump = a > k; break;
        case 0x35: case 0x3d: jump = a >= k; break;
        case 0x45: case 0x4d: jump = a & k; break;
        case 0x06: return p->k;
        case 0x16: return a;
        default: return 0; // valid() admits nothing else
        }
        p += jump ? p->yes : p->no;
    }
}

// Linux delivers SIGSYS even when it is blocked or ignored.
static void trap(struct task *t, unsigned data)
{
    struct frame *f = t->saved;
    struct siginfo info = {.signo = 31, .error = data, .code = 1, .addr = f->pc};
    info.data[1] = (unsigned)t->trace.nr | (uint64_t)AUDIT_ARCH << 32;
    struct signal_action *a = &t->proc->actions[31];
    if (a->handler == 1 || (t->sigmask & BIT_SIG(31))) {
        a->handler = 0;
        t->sigmask &= ~BIT_SIG(31);
    }
    frame_rollback(f, t->trace.nr);
    signal_direct(t, info);
}

static enum trace_entry report(struct task *t, unsigned action, const char *what)
{
    klog(KERN_INFO, "seccomp %s pid=%u comm=%s syscall=%d action=0x%x", what, t->tid, t->comm, t->trace.nr, action);
    return RUN_CALL;
}

enum trace_entry seccomp_check(struct task *t)
{
    struct trace *c = &t->trace;
    struct frame *f = t->saved;
    if (c->seccomp == 1) {
        if (f->x[8] == SYS_read || f->x[8] == SYS_write || f->x[8] == SYS_exit || f->x[8] == SYS_rt_sigreturn)
            return RUN_CALL;
        report(t, 0, "strict kill");
        thread_exit(t, -9);
        return LEAVE_CALL;
    }
    struct call data = {.nr = c->nr, .arch = AUDIT_ARCH, .pc = f->pc};
    memcpy(data.args, frame_arguments(f), sizeof data.args);
    unsigned result = ALLOW;
    bool log = false;
    for (struct filter *p = c->filter; p; p = p->prev) {
        unsigned r = run(p->code, &data);
        // The most restrictive action wins, as a signed value.
        if ((int)(r & 0xffff0000) < (int)(result & 0xffff0000)) {
            result = r;
            log = p->log;
        }
    }
    unsigned action = result & 0xffff0000, value = result & 0xffff;
    if (log && action != ALLOW)
        report(t, action, "filter");
    switch (action) {
    case ALLOW:
        return RUN_CALL;
    case LOGGED:
        return log ? RUN_CALL : report(t, action, "log");
    case ERRNO:
        f->x[0] = -(long)(value > 4095 ? 4095 : value);
        return SKIP_CALL;
    case TRAP:
        trap(t, value);
        return SKIP_CALL;
    case TRACE:
        if (c->allowed)
            return RUN_CALL; // the tracer has seen it, only recheck the rest
        if (!trace_enabled(c, TRACE_SECCOMP)) {
            f->x[0] = -ENOSYS;
            return SKIP_CALL;
        }
        c->allowed = true;
        c->data = value;
        if (c->swapped) {
            frame_reselect(f, c->x8);
            c->swapped = false;
        }
        trace_event(t, TRACE_SECCOMP, value);
        return LEAVE_CALL;
    case NOTIFY: // no listener can exist
        f->x[0] = -ENOSYS;
        return SKIP_CALL;
    case KILL_THREAD:
        if (t->proc->refs > 1) {
            thread_exit(t, -31);
            return LEAVE_CALL;
        }
        // fall through
    default:
        task_exit(t, -31);
        return LEAVE_CALL;
    }
}

static bool ancestor(struct filter *old, struct filter *f)
{
    if (!old)
        return true;
    while (f && f != old)
        f = f->prev;
    return f;
}

static long install_filter(struct task *t, unsigned flags, uintptr_t args)
{
    struct { uint16_t len, pad[3]; uintptr_t code; } prog;
    struct space *s = &t->proc->mm->space;
    struct trace *c = &t->trace;
    if (flags & ~(TSYNC | LOG | SPEC_ALLOW | TSYNC_ESRCH))
        return -EINVAL; // user notification has no listener here
    if (c->seccomp == 1)
        return -EINVAL;
    if (copy_from_user(s, &prog, args, sizeof prog))
        return -EFAULT;
    if (!prog.len || prog.len > MAX_PROGRAM)
        return -EINVAL;
    if (!t->priv.no_new_privs && !own_capable(t, CAP_SYS_ADMIN))
        return -EACCES;
    if (flags & TSYNC)
        for (unsigned i = 0; i < task_end; i++) {
            struct task *w = processes[i];
            if (w && w != t && w->proc == t->proc && w->saved &&
                (w->trace.seccomp == 1 || !ancestor(w->trace.filter, c->filter)))
                return flags & TSYNC_ESRCH ? -ESRCH : (long)pid_out(t, w->tid);
        }
    unsigned path = prog.len + 4 + (c->filter ? c->filter->path : 0);
    if (path > MAX_PATH)
        return -ENOMEM;
    struct filter *f = kmalloc(sizeof *f + prog.len * sizeof *f->code);
    if (!f)
        return -ENOMEM;
    *f = (struct filter){.prev = c->filter, .refs = 1, .len = prog.len, .path = path, .log = flags & LOG};
    int err = copy_from_user(s, f->code, prog.code, prog.len * sizeof *f->code) ? -EFAULT
              : valid(f->code, f->len)                                          ? 0
                                                                                : -EINVAL;
    if (err) {
        kfree(f);
        return err;
    }
    c->filter = f; // takes over the reference to prev
    c->seccomp = 2;
    if (flags & TSYNC)
        for (unsigned i = 0; i < task_end; i++) {
            struct task *w = processes[i];
            if (!w || w == t || w->proc != t->proc || !w->saved)
                continue;
            evict(w);
            filter_get(f);
            filter_put(w->trace.filter);
            w->trace.filter = f;
            w->trace.seccomp = 2;
            w->priv.no_new_privs |= t->priv.no_new_privs;
        }
    return 0;
}

long seccomp_call(struct task *t, unsigned op, unsigned flags, uintptr_t args)
{
    if (op == 0) {
        if (flags || args || t->trace.seccomp == 2)
            return -EINVAL;
        t->trace.seccomp = 1;
        return 0;
    }
    if (op == 1)
        return install_filter(t, flags, args);
    if (op == 2) { // GET_ACTION_AVAIL
        unsigned action;
        if (flags)
            return -EINVAL;
        if (copy_from_user(&t->proc->mm->space, &action, args, sizeof action))
            return -EFAULT;
        return action == KILL_PROCESS || action == KILL_THREAD || action == TRAP || action == ERRNO ||
               action == TRACE || action == LOGGED || action == ALLOW ? 0 : -EOPNOTSUPP;
    }
    return -EINVAL;
}

// PR_GET_SECCOMP and PR_SET_SECCOMP.
long seccomp_prctl(struct task *t, uint64_t *a)
{
    if (a[0] == 21)
        return t->trace.seccomp;
    return a[1] == 1 ? seccomp_call(t, 0, 0, 0) : a[1] == 2 ? seccomp_call(t, 1, 0, a[2]) : -EINVAL;
}
