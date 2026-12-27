// Signal generation, selection, child events and interrupted syscall completion.
// All transitions, including wait queue manipulation, run with IRQs masked.
#include <kernel/sysno.h>
#include <kernel/signal.h>
#include <kernel/disk.h>
#include <kernel/unix.h>
#include <kernel/smp.h>
#include <kernel/timer.h>
#include <kernel/ns.h>
#include <kernel/uring.h>
#include <kernel/tasks.h>

#define EXTRA 32
struct inbox {
    struct siginfo first[65], extra[EXTRA];
    unsigned count;
};
// The process queue must survive the leader's stack.
static struct inbox *shared(unsigned slot)
{
    return slot_inbox(slot);
}
_Static_assert(sizeof(struct inbox) + FRAME_BEHIND <= (TASK_PAGES - STACK_PAGES) * PAGE_SIZE, "inbox allocation");
static struct inbox *inbox(struct task *t)
{
    return direct(t->stack + STACK_PAGES * PAGE_SIZE);
}

void signal_init(struct task *t, struct task *p)
{
    inbox(t)->count = 0;
    if (p && p->proc == t->proc)
        return;
    shared(t->slot)->count = 0;
    t->proc->pending = t->pending = t->waitset = 0;
    memset(t->proc->itimers, 0, sizeof t->proc->itimers);
    t->proc->timers = NULL;
    t->proc->next_timer = 0;
    t->temporary = t->proc->continued = false;
    t->sleeping = NONE;
    t->alt = p ? p->alt : (struct altstack){0};
    if (p)
        memcpy(t->proc->actions, p->proc->actions, sizeof t->proc->actions);
    else
        memset(t->proc->actions, 0, sizeof t->proc->actions);
}

void signal_exec(struct task *t)
{
    t->proc->execed = true;
    t->alt = (struct altstack){0};
    timers_exit(t->proc);
    for (int i = 1; i <= 64; i++)
        if (t->proc->actions[i].handler != 1)
            t->proc->actions[i] = (struct signal_action){0};
}

bool signal_core(int sig)
{
    return (BIT_SIG(3) | BIT_SIG(4) | BIT_SIG(5) | BIT_SIG(6) | BIT_SIG(7) |
            BIT_SIG(8) | BIT_SIG(11) | BIT_SIG(24) | BIT_SIG(25) | BIT_SIG(31)) & BIT_SIG(sig);
}

// Outside of its namespace an init can be killed and stopped.
static bool ignored(struct task *t, int sig)
{
    if ((sig == 9 || sig == 19) && t->proc->pid != 1)
        return false;
    uintptr_t h = t->proc->actions[sig].handler;
    return h == 1 || (!h && (pid_init(t->proc) || sig == 17 || sig == 18 || sig == 23 || sig == 28));
}

// A staged page must finish before the next signal delivery boundary.
bool disk_interrupted(struct task *t)
{
    for (uint64_t mask = pending(t) & ~t->sigmask; mask; mask &= mask - 1)
        if (t->trace.tracer || !ignored(t, __builtin_ctzl(mask) + 1))
            return true;
    return false;
}

// A pending signal will end the group by default action.
static bool dying(struct task *t)
{
    for (uint64_t mask = pending(t) & ~t->sigmask; mask; mask &= mask - 1) {
        int sig = __builtin_ctzl(mask) + 1;
        if (!t->proc->actions[sig].handler && !ignored(t, sig) && !(BIT_SIG(sig) & STOPS))
            return true;
    }
    return false;
}

void signal_child(struct task *t, int code, int status)
{
    struct task *p = t->proc->parent;
    if (!p || !p->proc->refs)
        return;
    if (p->proc->refs == 1 && p->saved) {
        if (!p->cpu && p->sleeping == CHILD)
            task_ready(p);
    } else TASK_EACH(i) {
        struct task *w = processes[i];
        if (w && w->proc == p->proc && w->saved && !w->cpu && w->sleeping == CHILD)
            task_ready(w);
    }
    if (code >= 5 && (p->proc->actions[17].flags & 1))
        return;
    int sig = code >= 5 ? 17 : (int)t->proc->exit_signal;
    signal_send(p, (struct siginfo){.signo=sig, .code=code, .pid=t->proc->pid, .uid=t->uid, .status=status});
}

// The end of a child for a parent that ignores SIGCHLD but blocks it, from a
// sharer that holds tasks_lock. Nothing has to happen before the parent asks or
// takes the signal off its mask, see kernel/alone.c for the race with that.
void signal_note(struct task *p, struct siginfo info)
{
    uint64_t bit = BIT_SIG(info.signo);
    if (__atomic_load_n(&p->proc->pending, __ATOMIC_ACQUIRE) & bit)
        return;
    shared(p->proc->head->slot)->first[info.signo] = info;
    __atomic_fetch_or(&p->proc->pending, bit, __ATOMIC_SEQ_CST);
}

static int generate(struct task *t, struct siginfo info, bool direct)
{
    int sig = info.signo;
    if (!t->proc->refs || t->thread || !sig)
        return 0;
    uint64_t bit = BIT_SIG(sig);
    uint64_t clear = sig == 18 ? STOPS : bit & STOPS ? BIT_SIG(18) : 0;
    if (clear) {
        t->proc->pending &= ~clear;
        TASK_EACH(i) {
            struct task *w = processes[i];
            if (w && w->proc == t->proc)
                w->pending &= ~clear;
        }
    }
    if (sig == 18) {
        if (t->proc->stopped) {
            t->proc->stopped = 0;
            t->proc->continued = true;
            signal_child(t, 6, sig);
        }
        trace_continued(t);
        task_look_group(t->proc);
    }
    if (ignored(t, sig) && !t->trace.tracer && !((t->sigmask | t->waitset) & bit)) {
        bool wanted = false;
        if (direct || (t->proc->refs == 1 && t->saved))
            return 0; // no other thread that might want it
        TASK_EACH(i) {
            struct task *w = processes[i];
            if (w && w->proc == t->proc && w->saved && ((w->sigmask | w->waitset) & bit))
                wanted = true;
        }
        if (!wanted)
            return 0;
    }
    struct inbox *q = direct ? inbox(t) : shared(t->proc->head->slot);
    uint64_t *bits = direct ? &t->pending : &t->proc->pending;
    if (!(*bits & bit)) {
        q->first[sig] = info;
        *bits |= bit;
    } else if (sig >= 32) {
        if (q->count == EXTRA)
            return -EAGAIN;
        q->extra[q->count++] = info;
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST); // before anyone reads the mask, see kernel/alone.c
    if (direct)
        task_look(t);
    else
        task_look_group(t->proc);
    signalfd_notify();
    return 0;
}

int signal_direct(struct task *t, struct siginfo info)
{
    return generate(t, info, true);
}

int signal_send(struct task *t, struct siginfo info)
{
    return generate(t, info, false);
}

// Timers need to know whether their signal is really pending now.
int signal_queue(struct task *t, struct siginfo info, bool direct)
{
    uint64_t *bits = direct ? &t->pending : &t->proc->pending, bit = BIT_SIG(info.signo);
    if (info.signo < 32 && (*bits & bit))
        return -EAGAIN;
    int err = generate(t, info, direct);
    return err ? err : !!(*bits & bit);
}

void signal_group(unsigned group, int sig)
{
    for (unsigned i = 0; group && i < task_end; i++)
        if (processes[i] && processes[i] == processes[i]->proc->head &&
            processes[i]->proc->pgid == group)
            signal_send(processes[i], (struct siginfo){.signo=sig, .code=128});
}

int signal_take(struct task *t, uint64_t mask, struct siginfo *out)
{
    if (!(mask &= pending(t)))
        return 0;
    int sig = __builtin_ctzl(mask) + 1;
    bool local = t->pending & BIT_SIG(sig);
    struct inbox *q = local ? inbox(t) : shared(t->proc->head->slot);
    *out = q->first[sig];
    // The kernel keeps global numbers, the receiver wants its own.
    if (!out->pad && ((sig == 17 && out->code > 0) || !out->code || out->code == -6)) {
        out->pid = pid_out(t, out->pid);
        out->uid = uid_out(t, out->uid);
    }
    if (out->pad)
        timer_taken(t->proc, out);
    for (unsigned i = 0; i < q->count; i++) {
        if (q->extra[i].signo != sig)
            continue;
        q->first[sig] = q->extra[i];
        for (q->count--; i < q->count; i++)
            q->extra[i] = q->extra[i+1];
        return sig;
    }
    if (local)
        t->pending &= ~BIT_SIG(sig);
    else
        t->proc->pending &= ~BIT_SIG(sig);
    return sig;
}

void signal_discard(struct task *t, int sig)
{
    struct siginfo info;
    TASK_EACH(i) {
        struct task *w = processes[i];
        if (w && w->proc == t->proc && w->saved)
            while (signal_take(w, BIT_SIG(sig), &info)) {}
    }
}

void signal_mask(struct task *t, uint64_t mask)
{
    if (!t->temporary) {
        t->temporary = true;
        t->oldmask = t->sigmask;
        t->sigmask = mask & BLOCKABLE;
    }
}

void signal_unmask(struct task *t)
{
    if (t->temporary)
        t->sigmask = t->oldmask;
    t->temporary = false;
}

void signal_tick(void)
{
    TASK_EACH(i)
        if (processes[i] && processes[i] == processes[i]->proc->head)
            limit_cpu(processes[i]);
    timers_tick(monotonic_ns());
}

static void interrupt(struct task *t, bool restart)
{
    trace_interrupted(t, restart);
    if (t->sleeping != NONE && !t->trace.tracer)
        t->trace.phase = OUTSIDE;
    struct frame *f = t->saved;
    uint64_t *a = f->x;
    long ret = t->bad_buffer ? -EFAULT : t->bad_fd ? -EBADF : -EINTR;
    switch (t->sleeping) {
    case FUTEX: restart = false; break;
    case IPC:
        restart = false;
        f->pc += CALL_SIZE;
        break;
    case NONE: return;
    case DELAY: {
        uintptr_t rem = a[8] == SYS_nanosleep ? a[1] : a[1] ? 0 : a[3];
        uint64_t now = monotonic_ns();
        uint64_t left = t->wake > now ? t->wake - now : 0;
        long ts[2] = {left / 1000000000, left % 1000000000};
        if (rem && !t->bad_buffer && copy_to_user(&t->proc->mm->space, rem, ts, sizeof ts))
            ret = -EFAULT;
        break;
    }
    case FIFO_OPEN:
        close_fd(t, a[0]);
        a[0] = f->pad;
        if (restart)
            f->pc -= CALL_SIZE;
        break;
    case RETRY:
    case CHILD:
    case POLLING:
        if (t->sleeping == POLLING)
            restart = false;
        if (a[8] == SYS_io_uring_enter && (unsigned)t->progress) // requests already taken
            ret = (unsigned)t->progress;
        if (t->progress && ((a[8] >= SYS_read && a[8] <= SYS_pwritev) || a[8] == SYS_vmsplice || a[8] == SYS_preadv2 ||
                            a[8] == SYS_pwritev2 || a[8] == SYS_recvfrom || a[8] == SYS_recvmsg)) {
            ret = t->progress;
            restart = false;
        }
        if (a[8] == SYS_recvmmsg || a[8] == SYS_sendmmsg) {
            long done = batch_interrupted(t, 0);
            if (done) {
                ret = done;
                restart = false;
            }
        }
        if (!restart)
            f->pc += CALL_SIZE;
        break;
    default: break;
    }
    if (!restart || t->sleeping == DELAY || t->sleeping == SUSPEND || t->sleeping == SIGWAIT)
        a[0] = ret;
    uring_leave(t);
    t->progress = t->deadline = t->waitset = 0;
    t->sleeping = NONE;
    t->bad_buffer = t->bad_fd = false;
    cancel_wait(t);
    task_ready(t);
}

static bool stack_ready(struct task *t, int sig)
{
    return pages_ready(t, signal_stack(t, sig), SIGNAL_FRAME);
}

// An interrupted sleep reports the time left. Load that page before the sleep
// ends. deadline keeps its end while t waits for the disk instead. Without a
// wake time t is dying and waits for a page of exit_ready, not for the clock.
static void remainder_ready(struct task *t)
{
    uint64_t *a = t->saved->x;
    uintptr_t rem = a[8] == SYS_nanosleep ? a[1] : a[1] ? 0 : a[3];
    if (!t->deadline && (t->state != WAITING || !t->wake || !rem || !(t->trace.tracer || (pending(t) & ~t->sigmask))))
        return;
    uint64_t end = t->deadline ? t->deadline : t->wake;
    t->deadline = 0;
    bool ready = pages_ready(t, rem, sizeof(long[2]));
    if (ready) {
        t->wake = end;
        deadline_add(end);
        t->state = WAITING;
    } else
        t->deadline = end;
}

// A dying group releases robust locks, so their pages must be there.
static bool exit_ready(struct task *t)
{
    if (t->state == WAITING) {
        cancel_wait(t);
        task_ready(t);
    }
    return !futex_prepare(t, true);
}

// What signal_take would return.
static int signal_first(struct task *t, uint64_t eligible)
{
    uint64_t mask = pending(t) & eligible;
    return mask ? __builtin_ctzl(mask) + 1 : 0;
}

static bool frame_ready(struct task *t, int sig)
{
    if (!sig || ignored(t, sig) || !t->proc->actions[sig].handler)
        return true;
    interrupt(t, t->proc->actions[sig].flags & RESTART);
    return stack_ready(t, sig);
}

void signal_return(struct task *t)
{
    if (t->trace.stop) {
        if (!(pending(t) & BIT_SIG(9)))
            return;
        trace_continue(t, 7, 0);
        t->trace.injected = false;
    }
    // Check mapping identity before restarting the SVC or copying a
    // deferred result. A successful re-map at the same VA is still stale.
    if ((t->bad_buffer || t->bad_fd) && t->sleeping != DELAY) {
        if (t->sleeping == POLLING)
            signal_unmask(t);
        interrupt(t, false);
    }
    struct siginfo info;
    if (t->sleeping == SIGWAIT && !held(t) &&
        ((pending(t) & t->waitset) || t->state == READY)) {
        uint64_t *a = t->saved->x;
        if (!pages_ready(t, a[1], sizeof info))
            return;
        int sig = signal_take(t, t->waitset, &info);
        a[0] = !sig ? -EAGAIN : a[1] && copy_to_user(&t->proc->mm->space, a[1], &info, sizeof info)
            ? -EFAULT : sig;
        t->waitset = 0;
        t->sleeping = NONE;
        cancel_wait(t);
        task_ready(t);
    }
    if (disk_protected(t))
        return;
    if (t->proc->mm->space.oom) {
        task_exit(t, -9);
        return;
    }
    // A call approved at its entry stop runs before any signal.
    // So does one that starts over once a page is there, as if it had slept
    // for the page in the kernel.
    if ((t->trace.phase == ENTRY || t->sleeping == PAGING) && !(pending(t) & BIT_SIG(9)))
        return;
    // Readiness wins over a signal that arrived with it, as on Linux. The call
    // then succeeds and its temporary mask ends before anything is delivered.
    // A dying task must not consume an edge that another waiter needs.
    long ready;
    if (t->sleeping == POLLING && t->state == READY && !held(t) &&
        (pending(t) & ~t->sigmask) && !dying(t) && (ready = poll_ready(t))) {
        t->saved->x[0] = ready;
        t->saved->pc += CALL_SIZE;
        t->progress = t->deadline = 0;
        t->sleeping = NONE;
        signal_unmask(t);
    }
    if (t->sleeping == DELAY) {
        remainder_ready(t);
        if (t->deadline)
            return;
    }
    if (trace_work(t))
        return;
    bool handler = false;
    while (t->trace.injected || (pending(t) & ~t->sigmask)) {
        uint64_t eligible = ~t->sigmask;
        if (pending(t) & BIT_SIG(9))
            eligible = BIT_SIG(9);
        else if (held(t))
            eligible &= t->proc->actions[11].handler ? 0 : BIT_SIG(11);
        int sig;
        if (t->trace.injected && !(pending(t) & BIT_SIG(9))) {
            if (!frame_ready(t, t->sigmask & BIT_SIG(t->trace.inject) & BLOCKABLE ? 0 : t->trace.inject))
                return;
            if (!(sig = trace_injected(t, &info)))
                continue;
        } else {
            t->trace.injected = false;
            // A tracer hears of the signal first, no handler runs yet.
            if (!t->trace.tracer && !frame_ready(t, signal_first(t, eligible)))
                return;
            sig = signal_first(t, eligible);
            if (sig && (sig == 9 || (!t->trace.tracer && !ignored(t, sig) && !t->proc->actions[sig].handler &&
                                     !(BIT_SIG(sig) & STOPS))) && !exit_ready(t))
                return;
            sig = signal_take(t, eligible, &info);
            if (!sig)
                return;
            if (t->trace.tracer && sig != 9) {
                trace_signal(t, &info);
                return;
            }
        }
        if (ignored(t, sig))
            continue;
        struct signal_action *a = &t->proc->actions[sig];
        if (!a->handler) {
            if (BIT_SIG(sig) & STOPS) {
                evict_group(t);
                t->proc->stopped = sig;
                tasks_stopped = true;
                t->proc->continued = t->proc->reported = false;
                task_look_group(t->proc);
                signal_child(t, 5, sig);
                trace_group(t);
                if (t->trace.tracer)
                    trace_work(t);
                return;
            }
            if (!trace_exit(t, -sig, true))
                task_exit(t, -sig);
            return;
        }
        interrupt(t, a->flags & RESTART);
        if (!signal_frame(t, &info))
            task_exit(t, -11);
        handler = true;
        break;
    }
    if (!handler && t->trace.restart.code)
        trace_restart(t);
    if (t->state != WAITING && !held(t) && !rewound(t)) {
        t->sleeping = NONE;
        t->bad_buffer = t->bad_fd = false;
    }
}

bool signal_fault(struct task *t, uint64_t esr, uintptr_t far)
{
    unsigned ec = esr >> 26;
    int sig = 4, code = 1;
    uintptr_t addr = t->saved->pc;
    unsigned fault = esr & 0x3c; // translation, access flag or permission
    int err = 0;
    if ((ec == 0x20 || ec == 0x24) && fault - 4 <= 8) {
        // Cache maintenance reports a write but only needs to read.
        unsigned need = ec == 0x20 ? 4 : (esr & 0x140) == 0x40 ? 2 : 1;
        t->trapped = far;
        err = fault_resolve(t, far, need);
        t->trapped = 0;
        if (!err || err == FAULT_BLOCKED)
            return true;
    }
    if (disk_protected(t)) {
        // Retry the fault after a possible group teardown is safe.
        disk_wait(t);
        return true;
    }
    if (ec == 0x20 || ec == 0x24) {
        sig = (esr & 63) == 0x21 || err == FAULT_BUS ? 7 : 11;
        code = err == FAULT_BUS || err == FAULT_ACCESS ? 2 : 1;
        addr = far;
    } else if (ec == 0x22 || ec == 0x26) {
        sig = 7;
        addr = ec == 0x26 ? t->saved->usp : addr;
    } else if (ec == 0x3c || ec == 0x30 || ec == 0x32 || ec == 0x34) { // BRK, breakpoint, step, watchpoint
        sig = 5;
        code = ec == 0x3c ? BREAK_CODE : ec == 0x32 ? 2 : 4;
        addr = ec == 0x34 ? far : addr;
    } else if (ec == 0x2c) {
        sig = 8;
        code = esr & 32 ? 1 : esr & 1 ? 7 : esr & 2 ? 3 : esr & 4 ? 4 : esr & 8 ? 5 : 6;
    }
    if (t->trace.tracer) { // the tracer sees it before any handler
        struct signal_action *a = &t->proc->actions[sig];
        if (a->handler == 1 || (t->sigmask & BIT_SIG(sig))) {
            a->handler = 0;
            t->sigmask &= ~BIT_SIG(sig);
        }
        signal_direct(t, (struct siginfo){.signo=sig, .code=code, .addr=addr});
        return true;
    }
    if (t->proc->actions[sig].handler <= 1 || (t->sigmask & BIT_SIG(sig))) {
        if (!exit_ready(t))
            return true; // the instruction faults again
        task_fault_exit(t, -sig, addr);
        return false;
    }
    if (!stack_ready(t, sig))
        return true; // the instruction faults again
    struct siginfo info = {.signo=sig, .code=code, .addr=addr};
    if (!signal_frame(t, &info)) {
        task_fault_exit(t, -11, addr);
        return false;
    }
    return true;
}
