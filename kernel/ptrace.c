// ptrace requests, /proc/PID/mem and process_vm_readv and writev.
#include <kernel/sysno.h>
#include <kernel/signal.h>
#include <kernel/smp.h>
#include <kernel/ns.h>

#define OPTIONS (255u | EXITKILL)

// Same identity, not guarded and no more privileged, or CAP_SYS_PTRACE.
bool trace_allowed(struct task *p, struct task *t)
{
    return p->proc == t->proc || ns_capable(p, t->user, CAP_SYS_PTRACE) ||
           (p->uid == t->uid && p->uid == t->euid && p->uid == t->suid &&
            p->gid == t->gid && p->gid == t->egid && p->gid == t->sgid &&
            !t->proc->undumpable && !(t->priv.permitted & ~p->priv.permitted));
}

static long start_tracing(struct task *p, struct task *t, unsigned options, bool seize)
{
    if (t->proc == p->proc || t->thread || t->trace.tracer || !trace_allowed(p, t))
        return -EPERM;
    evict(t);
    trace_attach(t, p->proc->head, options, seize);
    if (!seize)
        signal_direct(t, (struct siginfo){.signo = 19, .code = 128});
    return 0;
}

static long syscall_info(struct task *p, struct task *t, size_t size, uintptr_t out)
{
    struct {
        unsigned char op, pad[3];
        unsigned arch;
        uint64_t pc, sp;
        union {
            struct { uint64_t nr, args[6]; unsigned data, end; } entry;
            struct { long value; unsigned char error; } exit;
        };
    } info = {.arch = AUDIT_ARCH, .pc = t->saved->pc, .sp = t->saved->usp};
    struct trace *c = &t->trace;
    size_t len = 24;
    if (c->kind == STOP_ENTRY || c->kind == STOP_SECCOMP) {
        bool filter = c->kind == STOP_SECCOMP;
        info.op = filter ? 3 : 1;
        info.entry.nr = (long)c->nr;
        memcpy(info.entry.args, frame_arguments(t->saved), sizeof info.entry.args);
        info.entry.data = filter ? c->data : 0;
        len = filter ? 84 : 80;
    } else if (c->kind == STOP_EXIT) {
        info.op = 2;
        info.exit.value = t->saved->x[0];
        info.exit.error = info.exit.value < 0 && info.exit.value >= -4095;
        len = 33;
    }
    if (copy_to_user(&p->proc->mm->space, out, &info, size < len ? size : len))
        return -EFAULT;
    return len;
}

long ptrace_call(struct task *p, uint64_t *a)
{
    struct space *s = &p->proc->mm->space;
    unsigned request = a[0];
    uintptr_t addr = a[2], data = a[3];
    if (!request) { // TRACEME
        struct task *parent = p->proc->parent;
        if (p->trace.tracer || !parent || !parent->proc->refs)
            return -EPERM;
        trace_attach(p, parent, 0, false);
        p->trace.group = false;
        return 0;
    }
    struct task *t = find_task(p, a[1]);
    if (!t || !t->saved)
        return -ESRCH;
    if (request == 16)
        return start_tracing(p, t, 0, false);
    if (request == 0x4206)
        return addr || (data & ~(uint64_t)OPTIONS) ? -EIO : start_tracing(p, t, data, true);
    struct trace *c = &t->trace;
    if (c->tracer != p->proc->head)
        return -ESRCH;
    task_look(t);
    if (request == 8) { // KILL
        signal_direct(t, (struct siginfo){.signo = 9, .code = 128});
        return 0;
    }
    if (request == 0x4207) { // INTERRUPT
        if (!c->seized)
            return -EIO;
        evict(t);
        c->trap = true;
        if (c->listening)
            c->stop = c->listening = 0;
        return 0;
    }
    if (!c->stop || c->listening)
        return -ESRCH;
    uint64_t word;
    struct siginfo info;
    switch (request) {
    case 1: case 2:
        if (force_access(&t->proc->mm->space, addr, &word, 8, false) != 8)
            return -EIO;
        return copy_to_user(s, data, &word, 8);
    case 4: case 5:
        return force_access(&t->proc->mm->space, addr, &data, 8, true) == 8 ? 0 : -EIO;
    case 7: case 9: case 24: case 31: case 32:
        if (data > 64)
            return -EIO;
        trace_continue(t, request, data);
        return 0;
    case 17: // DETACH
        if (data > 64)
            return -EIO;
        trace_continue(t, 7, data);
        trace_detach(t);
        return 0;
    case 0x4200:
        if (data & ~(uint64_t)OPTIONS)
            return -EINVAL;
        c->options = data;
        return 0;
    case 0x4201:
        word = c->stop >> 8 & 255; // fork, vfork, clone, exec and vfork done report a thread
        word = word && word < 6 ? pid_out(p, c->message) : c->message;
        return copy_to_user(s, data, &word, 8);
    case 0x4202:
        return !trace_info(t, &info, false) ? -EINVAL : copy_to_user(s, data, &info, sizeof info);
    case 0x4203:
        return copy_from_user(s, &info, data, sizeof info) ? -EFAULT : trace_info(t, &info, true) ? 0 : -EINVAL;
    case 0x4204: case 0x4205:
        return regset_call(p, t, addr, data, request == 0x4205);
    case 0x4208: // LISTEN
        if (!c->seized || c->stop >> 8 != TRACE_EVENT_STOP)
            return -EIO;
        c->listening = c->reported = true;
        if (c->trap) // SIGCONT came first
            c->stop = c->listening = 0;
        return 0;
    case 0x420a:
        return addr != 8 ? -EINVAL : copy_to_user(s, data, t->temporary ? &t->oldmask : &t->sigmask, 8);
    case 0x420b:
        if (addr != 8)
            return -EINVAL;
        if (copy_from_user(s, &word, data, 8))
            return -EFAULT;
        *(t->temporary ? &t->oldmask : &t->sigmask) = word & BLOCKABLE;
        return 0;
    case 0x420e:
        return syscall_info(p, t, addr, data);
    default:
        return ptrace_arch(p, t, request, addr, data);
    }
}

// /proc/PID/mem addresses the target by file offset, ignoring protection.
long proc_mem(struct task *p, struct task *t, uintptr_t buf, size_t len, long *pos, bool write)
{
    static char page[PAGE_SIZE];
    if (!trace_allowed(p, t))
        return -EACCES;
    if (t->proc->mm->space.root == 0)
        return 0;
    size_t done = 0;
    while (done < len) {
        size_t n = PAGE_SIZE - (*pos + done) % PAGE_SIZE;
        if (n > len - done)
            n = len - done;
        if (write && copy_from_user(&p->proc->mm->space, page, buf + done, n))
            return done && !copy_cold() ? (long)done : -EFAULT;
        size_t moved = force_access(&t->proc->mm->space, *pos + done, page, n, write);
        bool bad = !write && moved && copy_to_user(&p->proc->mm->space, buf + done, page, moved);
        if (copy_cold())
            return -EFAULT; // starts over, copying the same bytes again
        if (bad)
            return done ? (long)done : -EFAULT;
        done += moved;
        if (moved < n)
            break;
    }
    *pos += done;
    return done || !len ? (long)done : -EIO;
}

struct span { uintptr_t base; size_t len; };
static int load_spans(struct space *s, struct span *v, uintptr_t addr, size_t count, size_t *total)
{
    if (count > 1024)
        return -EINVAL;
    if (count && copy_from_user(s, v, addr, count * sizeof *v))
        return -EFAULT;
    *total = 0;
    for (size_t i = 0; i < count; i++)
        if (__builtin_add_overflow(*total, v[i].len, total) || *total > INT64_MAX)
            return -EINVAL;
    return 0;
}

// process_vm_readv and process_vm_writev obey the target's protection.
long vm_transfer(struct task *p, uint64_t *a)
{
    static struct span local[1024], remote[1024];
    static char page[PAGE_SIZE];
    struct space *s = &p->proc->mm->space;
    bool write = a[8] == SYS_process_vm_writev;
    size_t have, want;
    if (a[5])
        return -EINVAL;
    int err = load_spans(s, local, a[1], a[2], &have);
    if (!err)
        err = load_spans(s, remote, a[3], a[4], &want);
    if (err)
        return err;
    struct task *t = find_task(p, a[0]);
    if (!t || !t->saved)
        return -ESRCH;
    if (!trace_allowed(p, t))
        return -EPERM;
    size_t len = have < want ? have : want, done = 0, i = 0, j = 0, x = 0, y = 0;
    if (len > 0x7ffff000)
        len = 0x7ffff000;
    while (done < len) {
        if (x == local[i].len) {
            i++;
            x = 0;
            continue;
        }
        if (y == remote[j].len) {
            j++;
            y = 0;
            continue;
        }
        uintptr_t from = write ? local[i].base + x : remote[j].base + y;
        uintptr_t to = write ? remote[j].base + y : local[i].base + x;
        size_t n = PAGE_SIZE - from % PAGE_SIZE, room = PAGE_SIZE - to % PAGE_SIZE;
        n = n < room ? n : room;
        n = n < local[i].len - x ? n : local[i].len - x;
        n = n < remote[j].len - y ? n : remote[j].len - y;
        n = n < len - done ? n : len - done;
        struct space *other = &t->proc->mm->space;
        if (copy_from_user(write ? s : other, page, from, n) || copy_to_user(write ? other : s, to, page, n))
            return done && !copy_cold() ? (long)done : -EFAULT;
        done += n;
        x += n;
        y += n;
    }
    return done;
}
