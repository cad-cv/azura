// Ptrace stops as an overlay on ordinary task states, like a group stop.
// trace_syscall runs before a call, trace_work at every signal delivery point,
// trace_continue resumes. A tracer is a process, any of its threads may act.
#include <kernel/clone.h>
#include <kernel/sysno.h>
#include <kernel/signal.h>
#include <kernel/tasks.h>
#include <kernel/smp.h>
#include <kernel/timer.h>
#include <kernel/uring.h>

#define RESTARTSYS 512
#define RESTARTNOHAND 514
#define RESTARTBLOCK 516
#define SYSGOOD 1

void trace_notify(struct task *t, int code, int status)
{
    struct task *p = t->trace.tracer;
    if (!p || !p->proc->refs)
        return;
    TASK_EACH(i) {
        struct task *w = processes[i];
        if (w && w->proc == p->proc && w->saved && !w->cpu && w->sleeping == CHILD)
            task_ready(w);
    }
    if (code >= 4 && (p->proc->actions[17].flags & 1)) // SA_NOCLDSTOP
        return;
    signal_send(p, (struct siginfo){.signo = 17, .code = code, .pid = t->tid, .uid = t->uid, .status = status});
}

static void stop(struct task *t, enum trace_kind kind, unsigned code)
{
    struct trace *c = &t->trace;
    c->stop = code;
    c->kind = kind;
    c->reported = c->listening = false;
    if (kind == STOP_ENTRY || kind == STOP_EXIT || (MARK_SECCOMP && kind == STOP_SECCOMP))
        c->x7 = frame_mark(t->saved, kind == STOP_EXIT);
    if (kind == STOP_ENTRY || kind == STOP_EXIT) {
        c->message = kind == STOP_EXIT ? 2 : 1;
    }
    if (kind == STOP_ENTRY || kind == STOP_SECCOMP)
        c->jump = t->saved->pc;
    trace_notify(t, kind == STOP_GROUP ? 5 : 4, code & 127);
}

void trace_event(struct task *t, unsigned event, uint64_t message)
{
    t->trace.message = message;
    stop(t, event == TRACE_SECCOMP ? STOP_SECCOMP : STOP_EVENT, 5 | event << 8);
}

// The call restarts from its SVC when the tracer lets it go, so the ordinary
// dispatch path runs it. phase keeps that second trap from stopping again.
enum trace_entry trace_syscall(struct task *t)
{
    struct trace *c = &t->trace;
    struct frame *f = t->saved;
    if (c->phase == INSIDE)
        return RUN_CALL; // a sleeping call retries
    if (c->phase == OUTSIDE) {
        c->phase = ENTRY;
        c->nr = frame_number(f);
        c->x7 = -ENOSYS;
        c->swapped = c->allowed = false;
        c->jump = 0;
        if (c->tracer && c->mode != 7) {
            stop(t, STOP_ENTRY, 5 | (c->options & SYSGOOD ? 128 : 0));
            return LEAVE_CALL;
        }
    }
    if (frame_number(f) != c->nr) {
        c->x8 = f->x[8];
        frame_select(f, c->nr);
        c->swapped = true;
    }
    enum trace_entry next;
    if ((c->tracer && c->mode == 31) || c->nr < 0) {
        f->x[0] = frame_skipped(f, c->x7);
        next = SKIP_CALL;
    } else
        next = c->seccomp ? seccomp_check(t) : RUN_CALL;
    if (next != LEAVE_CALL)
        c->phase = INSIDE;
    return next;
}

// The call has its result. Returns true if this stops the thread.
static bool finish(struct task *t)
{
    struct trace *c = &t->trace;
    if (c->swapped)
        frame_reselect(t->saved, c->x8);
    if (c->jump)
        t->saved->pc = c->jump;
    c->swapped = false;
    c->jump = 0;
    c->phase = OUTSIDE;
    t->sleeping = NONE;
    if (!c->tracer || c->mode != 24)
        return false;
    stop(t, STOP_EXIT, 5 | (c->options & SYSGOOD ? 128 : 0));
    return true;
}

// Take a sleeping call apart before its thread stops. The tracer then sees the
// registers Linux shows, and may run other code before the call restarts.
static void abort_call(struct task *t)
{
    struct trace *c = &t->trace;
    struct frame *f = t->saved;
    uint64_t *a = f->x;
    struct restart r = {.svc = f->pc - (rewound(t) ? 0 : CALL_SIZE), .nr = a[8], .x0 = c->x0};
    long result = -EINTR;
    switch (t->sleeping) {
    case RETRY:
        if (t->progress && (a[8] == SYS_read || a[8] == SYS_write || (a[8] >= SYS_writev && a[8] <= SYS_pwrite64) ||
                            a[8] == SYS_recvfrom || a[8] == SYS_recvmsg)) {
            result = t->progress;
            break;
        }
        // fall through
    case CHILD:
        r.code = RESTARTSYS;
        break;
    case FIFO_OPEN:
        close_fd(t, a[0]);
        r.code = RESTARTSYS;
        break;
    case POLLING:
        r.code = a[8] == SYS_pselect6 || a[8] == SYS_ppoll ? RESTARTNOHAND : 0;
        r.deadline = t->deadline;
        break;
    case SUSPEND:
        r.code = RESTARTNOHAND;
        break;
    case DELAY: {
        bool absolute = a[8] == SYS_clock_nanosleep && a[1];
        uintptr_t rem = a[8] == SYS_nanosleep ? a[1] : absolute ? 0 : a[3];
        uint64_t now = monotonic_ns(), left = t->wake > now ? t->wake - now : 0;
        long ts[2] = {left / 1000000000, left % 1000000000};
        r.deadline = t->wake;
        r.code = absolute ? RESTARTNOHAND : RESTARTBLOCK;
        if (rem && copy_to_user(&t->proc->mm->space, rem, ts, sizeof ts)) {
            result = -EFAULT;
            r.code = 0;
        }
        break;
    }
    case FUTEX:
        r.deadline = t->wake;
        r.code = t->wake ? RESTARTBLOCK : RESTARTSYS;
        break;
    case IPC: // semtimedop always fails with EINTR
        r.code = a[8] == SYS_msgrcv || a[8] == SYS_msgsnd ? RESTARTNOHAND : 0;
        break;
    default: // SIGWAIT
        break;
    }
    f->pc = r.svc + CALL_SIZE;
    a[0] = r.code ? -(long)r.code : result;
    c->restart = r;
    uring_leave(t);
    t->progress = t->deadline = t->waitset = 0;
    t->sleeping = NONE;
    t->bad_buffer = t->bad_fd = false;
    cancel_wait(t);
    task_ready(t);
}

// Rewind before signals are considered, unless the tracer changed the result.
static void arm(struct task *t)
{
    struct restart *r = &t->trace.restart;
    struct frame *f = t->saved;
    if (!r->code || r->armed)
        return;
    r->armed = true;
    if (f->pc != r->svc + CALL_SIZE || (long)f->x[0] != -(long)r->code) {
        r->code = 0;
        return;
    }
    f->pc = r->svc;
    f->x[0] = r->x0;
    if (t->trace.step)
        f->psr |= SINGLE_STEP;
}

// Runs where signals are delivered. True means stopped or gone.
bool trace_work(struct task *t)
{
    struct trace *c = &t->trace;
    if (pending(t) & BIT_SIG(9))
        return false;
    if (c->exiting) {
        c->exiting = false;
        if (c->whole)
            task_exit(t, c->status);
        else
            thread_exit(t, c->status);
        return true;
    }
    unsigned pid = c->released;
    c->released = 0;
    if (pid && trace_enabled(c, TRACE_VFORK_DONE)) {
        trace_event(t, TRACE_VFORK_DONE, pid);
        return true;
    }
    bool settled = t->sleeping == NONE || t->sleeping == DELAY || t->sleeping == FUTEX || t->sleeping == FIFO_OPEN;
    if (c->phase == INSIDE && t->state != WAITING && settled && finish(t))
        return true;
    if (!c->tracer) {
        arm(t);
        return false;
    }
    if (c->trap || c->group || c->injected || (pending(t) & ~t->sigmask)) {
        if (t->sleeping != NONE) {
            abort_call(t);
            if (c->phase == INSIDE && finish(t))
                return true;
        }
    }
    arm(t);
    if (!c->trap && !c->group)
        return false;
    int sig = t->proc->stopped;
    c->trap = c->group = false;
    if (!sig && !c->seized)
        return false;
    c->message = 0;
    stop(t, sig ? STOP_GROUP : STOP_TRAP, (sig ? sig : 5) | (c->seized ? TRACE_EVENT_STOP << 8 : 0));
    return true;
}

void trace_signal(struct task *t, struct siginfo *info)
{
    *slot_info(t->slot) = *info;
    stop(t, STOP_SIGNAL, info->signo);
}

// The signal the tracer chose instead, zero to go on without one.
int trace_injected(struct task *t, struct siginfo *info)
{
    int sig = t->trace.inject;
    t->trace.injected = false;
    if (!sig)
        return 0;
    *info = *slot_info(t->slot);
    if (info->signo != sig)
        *info = (struct siginfo){.signo = sig, .pid = t->trace.tracer ? t->trace.tracer->proc->pid : 0};
    if (t->sigmask & BIT_SIG(sig) & BLOCKABLE) {
        signal_direct(t, *info);
        return 0;
    }
    return sig;
}

// A handler is about to run. Its frame must hold the final result.
void trace_interrupted(struct task *t, bool restart)
{
    struct restart *r = &t->trace.restart;
    struct frame *f = t->saved;
    f->psr &= ~SINGLE_STEP; // step mode then stops at the first instruction
    if (r->code && r->armed && f->pc == r->svc && !(r->code == RESTARTSYS && restart)) {
        f->pc += CALL_SIZE;
        f->x[0] = -EINTR;
    }
    r->code = 0;
}

// No handler runs. Relative sleeps continue through restart_syscall.
void trace_restart(struct task *t)
{
    struct restart *r = &t->trace.restart;
    struct frame *f = t->saved;
    if (r->code && r->armed && f->pc == r->svc) {
        if (r->code == RESTARTBLOCK) {
            f->x[8] = SYS_restart_syscall;
            return;
        }
        t->deadline = r->deadline;
    } else if (t->temporary && t->sleeping == NONE && t->state != WAITING)
        signal_unmask(t);
    r->code = 0;
}

long trace_resume_call(struct task *t, uint64_t *a)
{
    struct restart *r = &t->trace.restart;
    if (r->code != RESTARTBLOCK)
        return -EINTR;
    r->code = 0;
    a[8] = r->nr;
    a[0] = t->trace.x0 = r->x0;
    if (r->nr == SYS_futex) {
        t->deadline = r->deadline;
        return futex_call(t, a);
    }
    t->wake = r->deadline;
    deadline_add(t->wake);
    t->sleeping = DELAY;
    return 0;
}

// Every traced thread reports a group stop itself.
void trace_group(struct task *t)
{
    TASK_EACH(i)
        if (processes[i] && processes[i]->proc == t->proc && processes[i]->saved && processes[i]->trace.tracer)
            processes[i]->trace.group = true;
    task_look_group(t->proc);
}

void trace_continued(struct task *t)
{
    TASK_EACH(i) {
        struct task *w = processes[i];
        if (!w || w->proc != t->proc)
            continue;
        w->trace.group = false;
        // Remember it for a tracer that has not asked to listen yet.
        if (w->trace.seized && w->trace.stop)
            w->trace.trap = true;
        if (w->trace.listening) {
            w->trace.stop = 0;
            w->trace.listening = false;
        }
    }
}

// True if the thread stops first. trace_work finishes the exit.
bool trace_exit(struct task *t, int status, bool whole)
{
    struct trace *c = &t->trace;
    if (!trace_enabled(c, TRACE_EXIT) || (pending(t) & BIT_SIG(9)))
        return false;
    c->exiting = true;
    c->whole = whole;
    c->status = status;
    trace_event(t, TRACE_EXIT,
                status < 0 ? -status | (signal_core(-status) && rlimit(t->proc, LIMIT_CORE) ? 128 : 0) : status << 8);
    return true;
}

void trace_exec(struct task *t, unsigned tid)
{
    struct trace *c = &t->trace;
    c->swapped = false;
    c->jump = 0;
    c->restart.code = 0;
    debug_clear(t);
    if (trace_enabled(c, TRACE_EXEC))
        trace_event(t, TRACE_EXEC, tid);
    else if (c->tracer && !c->seized)
        signal_direct(t, (struct siginfo){.signo = 5, .pid = t->proc->pid});
}

void trace_attach(struct task *t, struct task *tracer, unsigned options, bool seized)
{
    struct trace *c = &t->trace;
    c->tracer = tracer;
    tasks_traced = true;
    c->options = options;
    c->seized = seized;
    c->mode = 7;
    c->stop = 0;
    c->trap = c->listening = c->injected = false;
    c->group = t->proc->stopped;
    task_look(t);
}

void trace_detach(struct task *t)
{
    struct trace *c = &t->trace;
    c->tracer = NULL;
    c->options = c->stop = 0;
    c->trap = c->group = c->listening = c->seized = c->step = false;
    if (t->saved)
        t->saved->psr &= ~SINGLE_STEP;
    debug_clear(t);
    task_look(t);
}

// Resume with an optional signal. Only a signal stop can replace its own.
void trace_continue(struct task *t, unsigned request, int sig)
{
    struct trace *c = &t->trace;
    struct frame *f = t->saved;
    if (c->stop) {
        if (c->kind == STOP_ENTRY || c->kind == STOP_EXIT || (MARK_SECCOMP && c->kind == STOP_SECCOMP))
            c->x7 = frame_unmark(f, c->x7, c->kind == STOP_EXIT);
        if (c->kind == STOP_ENTRY || c->kind == STOP_EXIT) {
            if (sig)
                signal_direct(t, (struct siginfo){.signo = sig, .code = 128});
        }
        if (c->kind == STOP_ENTRY || c->kind == STOP_SECCOMP) {
            uint64_t next = c->jump;
            c->jump = f->pc == next ? 0 : f->pc;
            f->pc = next - CALL_SIZE;
        }
        if (c->kind == STOP_SIGNAL) {
            c->injected = true;
            c->inject = sig;
        }
    }
    c->stop = 0;
    c->listening = false;
    c->step = request == 9 || request == 32;
    c->mode = request == 32 ? 31 : request == 9 ? 7 : request;
    f->psr = c->step ? f->psr | SINGLE_STEP : f->psr & ~SINGLE_STEP;
    task_look(t);
}

void trace_start(struct task *t, struct task *p)
{
    t->trace = (struct trace){0};
    if (!p)
        return;
    t->trace.seccomp = p->trace.seccomp;
    t->trace.filter = p->trace.filter;
    filter_get(t->trace.filter);
}

// The child has its registers. Attach it before either side runs.
void trace_created(struct task *p, struct task *t, uint64_t flags, unsigned signal)
{
    struct trace *c = &p->trace;
    t->saved->psr &= ~SINGLE_STEP;
    if (c->swapped)
        frame_reselect(t->saved, c->x8);
    if (!c->tracer || (flags & CLONE_UNTRACED))
        return;
    unsigned event = flags & CLONE_VFORK ? TRACE_VFORK : signal == SIGCHLD ? TRACE_FORK : TRACE_CLONE;
    bool report = trace_enabled(c, event);
    if (report || (flags & CLONE_PTRACE)) {
        trace_attach(t, c->tracer, c->options, c->seized);
        if (c->seized)
            t->trace.trap = true;
        else
            signal_direct(t, (struct siginfo){.signo = 19, .code = 128});
    }
    if (report)
        trace_event(p, event, t->tid);
}

// The tracing process is gone. Its tracees run on, or die if they asked to.
void trace_orphans(struct task *leader)
{
    if (!tasks_traced)
        return;
    bool others = false;
    TASK_EACH(i) {
        struct task *t = processes[i];
        if (!t || t->trace.tracer != leader) {
            others |= t && t->trace.tracer;
            continue;
        }
        if (t->saved) {
            if (t->trace.options & EXITKILL)
                signal_direct(t, (struct siginfo){.signo = 9, .code = 128});
            if (t->trace.stop)
                trace_continue(t, 7, t->trace.kind == STOP_SIGNAL ? t->trace.stop & 127 : 0);
            trace_detach(t);
            continue;
        }
        t->trace.tracer = NULL;
        if (t != t->proc->head)
            task_reap(t);
        else if (!t->proc->refs && t->proc->parent != leader)
            exit_notify(t);
    }
    tasks_traced = others;
}

// The thread is gone. A zombie keeps only its tracer.
void trace_release(struct task *t)
{
    struct trace *c = &t->trace;
    struct task *tracer = c->tracer;
    filter_put(c->filter);
    *c = (struct trace){.tracer = tracer};
}

// PTRACE_GETSIGINFO and PTRACE_SETSIGINFO.
bool trace_info(struct task *t, struct siginfo *info, bool set)
{
    struct trace *c = &t->trace;
    if (c->kind == STOP_GROUP && !c->seized)
        return false;
    if (c->kind != STOP_SIGNAL) {
        if (!set)
            *info = (struct siginfo){.signo = c->stop & 127, .code = c->stop, .pid = t->tid, .uid = t->uid};
        return true;
    }
    if (set)
        *slot_info(t->slot) = *info;
    else
        *info = *slot_info(t->slot);
    return true;
}
