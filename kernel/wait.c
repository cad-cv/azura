// wait4 and waitid over children and tracees.
#include <kernel/signal.h>
#include <kernel/ns.h>
#include <kernel/tasks.h>

#define NOHANG 1
#define STOPPED 2 // WUNTRACED
#define EXITED 4
#define CONTINUED 8
#define NOWAIT 0x1000000
#define NOTHREAD 0x20000000
#define ALL 0x40000000
#define CLONED 0x80000000

enum event { NOTHING, TRACE_STOPPED, EXIT, STOP, CONTINUE };
struct query { int type; unsigned id; unsigned options; struct file *pidfd; };

static bool selected(struct task *p, struct task *t, struct query *q, bool traced)
{
    if (q->pidfd       ? t != pidfd_task(q->pidfd)
        : q->type == 1 ? t->tid != q->id
                       : q->type == 2 && t->proc->pgid != (q->id ? q->id : p->proc->pgid))
        return false;
    return traced || (q->options & ALL) || (t->proc->exit_signal != 17) == !!(q->options & CLONED);
}

static enum event look(struct task *t, struct query *q, bool traced)
{
    bool dead = t == t->proc->head ? !t->proc->refs && !t->proc->lingering : !t->saved;
    if (dead)
        return (q->options & EXITED) && (traced || !t->trace.tracer) ? EXIT : NOTHING;
    if (traced && t->trace.stop && !t->trace.reported)
        return TRACE_STOPPED;
    if (!t->proc->refs || t != t->proc->head)
        return NOTHING;
    if (t->proc->continued && (q->options & CONTINUED))
        return CONTINUE;
    return !traced && t->proc->stopped && !t->proc->reported && (q->options & STOPPED) ? STOP : NOTHING;
}

static struct task *scan(struct task *p, struct query *q, enum event *event, bool *found)
{
    struct task *head = p->proc->head;
    for (struct task *t = p->proc->children; t; t = t->proc->sibling)
        if (t->trace.tracer != head && selected(p, t, q, false)) {
            *found = true;
            if ((*event = look(t, q, false)))
                return t;
        }
    if (!tasks_traced)
        return NULL;
    TASK_EACH(i) {
        struct task *t = processes[i];
        if (!t || t->trace.tracer != head || !selected(p, t, q, true))
            continue;
        *found = true;
        if ((*event = look(t, q, true)))
            return t;
    }
    return NULL;
}

// The tracer collects a foreign process first, then its parent can.
static void consume(struct task *p, struct task *t, enum event event)
{
    switch (event) {
    case TRACE_STOPPED: t->trace.reported = true; break;
    case STOP: t->proc->reported = true; break;
    case CONTINUE: t->proc->continued = false; break;
    default:
        if (t != t->proc->head || t->proc->parent == p->proc->head) {
            t->trace.tracer = NULL;
            if (t == t->proc->head) {
                p->proc->children_user += t->proc->user_ns + t->proc->children_user;
                p->proc->children_system += t->proc->system_ns + t->proc->children_system;
            }
            task_reap(t);
        } else {
            t->trace.tracer = NULL;
            exit_notify(t);
        }
    }
}

int wait_status(struct task *t)
{
    return t->status < 0 ? (-t->status | (signal_core(-t->status) && rlimit(t->proc, LIMIT_CORE) ? 128 : 0))
                         : t->status << 8;
}

static int encode(struct task *t, enum event event)
{
    switch (event) {
    case TRACE_STOPPED: return t->trace.stop << 8 | 127;
    case STOP: return t->proc->stopped << 8 | 127;
    case CONTINUE: return 0xffff;
    default: return wait_status(t);
    }
}

static long block(struct task *p, struct frame *f)
{
    // Retry the same SVC with intact arguments after a child transition.
    f->pc -= CALL_SIZE;
    p->sleeping = CHILD;
    p->state = WAITING;
    return 0;
}

// CPU time of the thread or process. The other counters stay zero.
static int put_usage(struct space *s, uintptr_t out, struct task *t, bool thread)
{
    uint64_t u = thread ? t->user_ns : t->proc->user_ns, k = thread ? t->system_ns : t->proc->system_ns;
    long usage[18] = {u / 1000000000, u / 1000 % 1000000, k / 1000000000, k / 1000 % 1000000};
    return copy_to_user(s, out, usage, sizeof usage);
}

long task_wait(struct task *p, struct frame *f)
{
    uint64_t *a = f->x;
    int pid = a[0], status;
    unsigned options = a[2];
    if (options & ~(NOHANG | STOPPED | CONTINUED | NOTHREAD | ALL | CLONED))
        return -EINVAL;
    if (pid == INT32_MIN)
        return -ESRCH;
    struct query q = {.type = pid > 0 ? 1 : pid == -1 ? 0 : 2, .id = pid < 0 ? 0u - (unsigned)pid : (unsigned)pid,
                      .options = options | EXITED};
    if (q.id && !(q.id = pid_in(p, q.id)))
        return -ECHILD;
    enum event event = NOTHING;
    bool found = false;
    struct task *t = scan(p, &q, &event, &found);
    if (!t)
        return !found ? -ECHILD : options & NOHANG ? 0 : block(p, f);
    status = encode(t, event);
    struct space *s = &p->proc->mm->space;
    if ((a[1] && copy_to_user(s, a[1], &status, sizeof status)) ||
        (a[3] && put_usage(s, a[3], t, t != t->proc->head)))
        return -EFAULT;
    unsigned result = pid_out(p, t->tid);
    consume(p, t, event);
    return result;
}

long waitid_call(struct task *p, struct frame *f)
{
    uint64_t *a = f->x;
    unsigned options = a[3];
    if ((options & ~(NOHANG | STOPPED | EXITED | CONTINUED | NOWAIT | NOTHREAD | ALL | CLONED)) ||
        !(options & (STOPPED | EXITED | CONTINUED)) || a[0] > 3)
        return -EINVAL;
    struct query q = {.type = a[0], .id = a[1], .options = options};
    if ((q.type == 1 && (int)q.id <= 0) || (q.type == 2 && (int)q.id < 0))
        return -EINVAL;
    if ((q.type == 1 || q.type == 2) && q.id && !(q.id = pid_in(p, q.id)))
        return -ECHILD;
    if (q.type == 3) {
        q.pidfd = getfile(p, a[1]);
        if ((int)a[1] < 0)
            return -EINVAL;
        if (!q.pidfd || !q.pidfd->pidfd)
            return -EBADF;
    }
    enum event event = NOTHING;
    bool found = false;
    struct task *t = scan(p, &q, &event, &found);
    struct siginfo info = {0};
    if (t) {
        info.signo = 17;
        info.pid = pid_out(p, t->tid);
        info.uid = uid_out(p, t->uid);
        info.status = event == EXIT ? (t->status < 0 ? -t->status : t->status) :
                      event == CONTINUE ? 18 : event == STOP ? t->proc->stopped : (int)t->trace.stop;
        info.code = event == CONTINUE ? 6 : event == STOP ? 5 : event == TRACE_STOPPED ? 4 :
                    t->status >= 0 ? 1 : signal_core(-t->status) && rlimit(t->proc, LIMIT_CORE) ? 3 : 2;
    } else if (!found)
        return -ECHILD;
    else if (!(options & NOHANG)) {
        if (q.pidfd && (q.pidfd->flags & 04000))
            return -EAGAIN;
        return block(p, f);
    }
    struct space *s = &p->proc->mm->space;
    // Linux writes only these fields, the rest of siginfo stays as it was.
    int out[7] = {info.signo, 0, info.code, 0, info.pid, info.uid, info.status};
    if (a[2] && (copy_to_user(s, a[2], out, 12) || copy_to_user(s, a[2] + 16, out + 4, 12)))
        return -EFAULT;
    if (a[4] && t && put_usage(s, a[4], t, t != t->proc->head))
        return -EFAULT;
    if (t && !(options & NOWAIT))
        consume(p, t, event);
    return 0;
}
