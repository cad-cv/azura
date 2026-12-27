// System call numbers and arguments. call_translate turns the native registers
// into the generic view that the kernel dispatches on, call_settle brings the
// result or a rewound call back. arch_call serves what only x86_64 has.
#include <kernel/sysno.h>
#include <kernel/boot.h>
#include <kernel/timer.h>
#include <kernel/vfs.h>
#include "numbers.h"

#define HERE ((uint64_t)-100) // AT_FDCWD
#define NATIVE 0x10000 // marks numbers without a generic counterpart
#define VIEW(nr, form, ...) do { \
    uint64_t v[6] = {__VA_ARGS__}; \
    memcpy(f->x, v, sizeof v); \
    f->x[6] = form; \
    f->x[8] = nr; \
} while (0)

// The older calls that the generic table left out in favour of newer ones.
static bool legacy(struct frame *f, long nr)
{
    uint64_t a = f->x[RDI], b = f->x[RSI], c = f->x[RDX], d = f->x[R10], e = f->x[R8];
    switch (nr) {
    case 2: VIEW(SYS_openat, 0, HERE, a, b, c); break; // open
    case 4: VIEW(SYS_newfstatat, 0, HERE, a, b, 0); break; // stat
    case 6: VIEW(SYS_newfstatat, 0, HERE, a, b, 0x100); break; // lstat
    case 7: VIEW(SYS_ppoll, FORM_MILLISECONDS, a, b, c); break; // poll
    case 21: VIEW(SYS_faccessat, 0, HERE, a, b); break; // access
    case 22: VIEW(SYS_pipe2, 0, a, 0); break; // pipe
    case 23: VIEW(SYS_pselect6, FORM_TIMEVAL, a, b, c, d, e); break; // select
    case 33: VIEW(SYS_dup3, FORM_DUP2, a, b, 0); break; // dup2
    case 34: VIEW(SYS_ppoll, 0, 0, 0, 0); break; // pause, a poll of nothing
    case 37: VIEW(SYS_setitimer, FORM_ALARM, 0, (unsigned)a); break; // alarm
    case 56: VIEW(SYS_clone, 0, a, b, c, e, d); break; // clone has the last two swapped
    case 57: VIEW(SYS_clone, 0, 17); break; // fork
    case 58: VIEW(SYS_clone, 0, 0x4111); break; // vfork
    case 82: VIEW(SYS_renameat, 0, HERE, a, HERE, b); break; // rename
    case 83: VIEW(SYS_mkdirat, 0, HERE, a, b); break; // mkdir
    case 84: VIEW(SYS_unlinkat, 0, HERE, a, 0x200); break; // rmdir
    case 85: VIEW(SYS_openat, 0, HERE, a, 01101, b); break; // creat
    case 86: VIEW(SYS_linkat, 0, HERE, a, HERE, b, 0); break; // link
    case 87: VIEW(SYS_unlinkat, 0, HERE, a, 0); break; // unlink
    case 88: VIEW(SYS_symlinkat, 0, a, HERE, b); break; // symlink
    case 89: VIEW(SYS_readlinkat, 0, HERE, a, b, c); break; // readlink
    case 90: VIEW(SYS_fchmodat, 0, HERE, a, b); break; // chmod
    case 92: VIEW(SYS_fchownat, 0, HERE, a, b, c, 0); break; // chown
    case 94: VIEW(SYS_fchownat, 0, HERE, a, b, c, 0x100); break; // lchown
    case 111: VIEW(SYS_getpgid, 0, 0); break; // getpgrp
    case 132: VIEW(SYS_utimensat, FORM_SECONDS, HERE, a, b, 0); break; // utime
    case 133: VIEW(SYS_mknodat, 0, HERE, a, b, c); break; // mknod
    case 213: VIEW((int)a > 0 ? SYS_epoll_create1 : NATIVE + 213, 0, 0); break; // epoll_create
    case 232: VIEW(SYS_epoll_pwait, 0, a, b, c, d, 0, 8); break; // epoll_wait
    case 235: VIEW(SYS_utimensat, FORM_TIMEVAL, HERE, a, b, 0); break; // utimes
    case 253: VIEW(SYS_inotify_init1, 0, 0); break; // inotify_init
    case 261: VIEW(SYS_utimensat, FORM_TIMEVAL, a, b, c, 0); break; // futimesat
    case 282: VIEW(SYS_signalfd4, 0, a, b, c, 0); break; // signalfd
    case 284: VIEW(SYS_eventfd2, 0, a, 0); break; // eventfd
    default: return false;
    }
    return true;
}

void call_translate(struct frame *f, long nr)
{
    f->x[CALL_NR] = nr;
    unsigned generic = (unsigned long)nr < sizeof generic_number / sizeof *generic_number ? generic_number[nr] : 0;
    if (!generic && (unsigned long)nr < 335 && legacy(f, nr))
        return;
    memcpy(f->x, f->x + RDI, 6 * sizeof *f->x);
    f->x[6] = FORM_PLAIN;
    f->x[8] = generic ? generic : nr >= 424 ? (uint64_t)nr : NATIVE | (nr & 0xffff);
}

// x[CALL_NR] stays, so a tracer's choice counts only for this run.
void frame_select(struct frame *f, int nr)
{
    uint64_t number = f->x[CALL_NR];
    call_translate(f, nr);
    f->x[CALL_NR] = number;
}

void call_settle(struct frame *f)
{
    if (f->form != FRAME_CALL)
        return;
    f->form = f->pc == f->next ? FRAME_SYSRET : FRAME_PLAIN;
    if (f->pc != f->next - CALL_SIZE) {
        f->x[RAX] = f->x[0];
        return;
    }
    // It runs again. trace_restart may have turned it into restart_syscall.
    f->x[RAX] = f->x[8] == SYS_restart_syscall ? 219 : f->x[CALL_NR];
    if (!(f->psr & (SINGLE_STEP | RESUME_FLAG))) // SYSRET would drop RF
        f->form = FRAME_SYSRET;
}

static long thread_area(struct task *t, unsigned code, uint64_t value)
{
    struct frame *f = t->saved;
    uint64_t *base = code == 0x1002 || code == 0x1003 ? &f->tls : &f->gs;
    switch (code) {
    case 0x1001: case 0x1002: // ARCH_SET_GS and ARCH_SET_FS
        if (value >= USER_TOP)
            return -EPERM;
        *base = value;
        return 0;
    case 0x1003: case 0x1004:
        return copy_to_user(&t->proc->mm->space, value, base, 8) ? -EFAULT : 0;
    default:
        return -EINVAL;
    }
}

long arch_call(struct task *t, uint64_t *a)
{
    unsigned nr = a[8] & 0xffff;
    switch (a[8]) {
    case NATIVE + 158:
        return thread_area(t, a[0], a[1]);
    case NATIVE + 201: { // time
        long now = (monotonic_ns() + realtime_offset()) / SECOND;
        return a[0] && copy_to_user(&t->proc->mm->space, a[0], &now, sizeof now) ? -EFAULT : now;
    }
    case NATIVE + 213:
        return -EINVAL;
    default:
        log_probe(a[8] & NATIVE ? nr : a[8], NULL, 0);
        return -ENOSYS;
    }
}
