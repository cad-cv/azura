// Resource limits. limit_call serves getrlimit, setrlimit and prlimit64, the
// limit_* helpers enforce what fork, exec, mmap and the timer tick ask about.
#include <kernel/sysno.h>
#include <kernel/signal.h>
#include <kernel/ns.h>
#include <kernel/vfs.h>

// Four limits have their own fields in struct process, the others share a table.
static uint64_t *slot(struct process *p, unsigned which, bool hard)
{
    switch (which) {
    case LIMIT_FSIZE: return hard ? &p->fsize_hard : &p->fsize_limit;
    case LIMIT_NPROC: return hard ? &p->nproc_hard : &p->nproc_limit;
    case LIMIT_NOFILE: return hard ? &p->fd_hard : &p->fd_limit;
    case LIMIT_STACK: return hard ? &p->stack_hard : &p->stack_limit;
    default: return &p->limits[which][hard];
    }
}

uint64_t rlimit(struct process *p, enum resource which)
{
    return *slot(p, which, false);
}

void limits_start(struct process *p, struct process *parent)
{
    if (parent) {
        memcpy(p->limits, parent->limits, sizeof p->limits);
        for (unsigned i = 0; i < LIMITS; i++)
            for (unsigned hard = 0; hard < 2; hard++)
                *slot(p, i, hard) = *slot(parent, i, hard);
        return;
    }
    for (unsigned i = 0; i < LIMITS; i++)
        *slot(p, i, false) = *slot(p, i, true) = UNLIMITED;
    p->stack_limit = USER_STACK;
    p->fd_limit = p->fd_hard = NFILE;
    p->limits[LIMIT_MEMLOCK][0] = p->limits[LIMIT_MEMLOCK][1] = 8UL << 20;
    for (unsigned i = 13; i < 15; i++) // NICE and RTPRIO grant nothing by default
        p->limits[i][0] = p->limits[i][1] = 0;
}

static bool same_owner(struct task *t, struct task *target)
{
    return t->uid == target->uid && t->uid == target->euid && t->uid == target->suid &&
           t->gid == target->gid && t->gid == target->egid && t->gid == target->sgid;
}

long limit_call(struct task *t, uint64_t *a)
{
    struct space *s = &t->proc->mm->space;
    bool full = a[8] == SYS_prlimit64;
    unsigned which = full ? a[1] : a[0];
    uintptr_t new = full ? a[2] : a[8] == SYS_setrlimit ? a[1] : 0;
    uintptr_t old = full ? a[3] : a[8] == SYS_getrlimit ? a[1] : 0;
    if (!full && !a[1])
        return -EFAULT;
    uint64_t next[2];
    if (new && copy_from_user(s, next, new, sizeof next))
        return -EFAULT;
    struct task *target = full && a[0] ? find_task(t, a[0]) : t;
    if (!target || !target->proc->refs)
        return -ESRCH;
    if (target->proc != t->proc && !same_owner(t, target) && !capable(t, CAP_SYS_RESOURCE))
        return -EPERM;
    if (which >= LIMITS)
        return -EINVAL;
    struct process *p = target->proc;
    uint64_t limit[2] = {*slot(p, which, false), *slot(p, which, true)};
    if (new) {
        if (next[0] > next[1])
            return -EINVAL;
        if (next[1] > limit[1] && !capable(t, CAP_SYS_RESOURCE))
            return -EPERM;
        if (which == LIMIT_NOFILE && next[1] > NFILE) // the descriptor table cannot grow
            return -EPERM;
    }
    // Before the change, so that a replay for a cold page still sees them.
    if (old && copy_to_user(s, old, limit, sizeof limit))
        return -EFAULT;
    if (new) {
        *slot(p, which, false) = next[0];
        *slot(p, which, true) = next[1];
    }
    return 0;
}

void limits_proc(struct process *p)
{
    static const char *const rows[LIMITS][2] = {
        {"Max cpu time             ", "seconds"}, {"Max file size            ", "bytes"},
        {"Max data size            ", "bytes"}, {"Max stack size           ", "bytes"},
        {"Max core file size       ", "bytes"}, {"Max resident set         ", "bytes"},
        {"Max processes            ", "processes"}, {"Max open files           ", "files"},
        {"Max locked memory        ", "bytes"}, {"Max address space        ", "bytes"},
        {"Max file locks           ", "locks"}, {"Max pending signals      ", "signals"},
        {"Max msgqueue size        ", "bytes"}, {"Max nice priority        ", ""},
        {"Max realtime priority    ", ""}, {"Max realtime timeout     ", "us"}};
    emit("Limit                     Soft Limit           Hard Limit           Units     \n");
    for (unsigned i = 0; i < LIMITS; i++) {
        emit("%s ", rows[i][0]);
        for (unsigned hard = 0; hard < 2; hard++) {
            uint64_t n = *slot(p, i, hard);
            unsigned width = 9;
            if (n == UNLIMITED)
                emit("unlimited");
            else {
                width = 1;
                for (uint64_t m = n; m > 9; m /= 10)
                    width++;
                emit("%l", n);
            }
            while (width++ < 21)
                emit(" ");
        }
        emit("%s\n", rows[i][1]);
    }
}

// Linux counts threads against the real user's limit.
static uint64_t owned(unsigned uid)
{
    uint64_t count = 0;
    for (unsigned i = 0; i < task_end; i++)
        count += processes[i] && processes[i]->saved && processes[i]->uid == uid;
    return count;
}

bool limit_processes(struct task *t)
{
    return t->uid && t->proc->nproc_limit != UNLIMITED && !capable(t, CAP_SYS_RESOURCE) &&
           !capable(t, CAP_SYS_ADMIN) && owned(t->uid) >= t->proc->nproc_limit;
}

bool limit_crowded(struct task *t)
{
    return t->uid && t->proc->nproc_limit != UNLIMITED && owned(t->uid) > t->proc->nproc_limit;
}

// Whether mapping start..end would pass RLIMIT_AS, or RLIMIT_DATA for private
// writable memory. Pages the new range replaces are not counted twice.
bool limit_memory(struct task *t, uintptr_t start, uintptr_t end, bool data)
{
    uint64_t as = rlimit(t->proc, LIMIT_AS);
    uint64_t heap = data ? rlimit(t->proc, LIMIT_DATA) : UNLIMITED;
    if (as == UNLIMITED && heap == UNLIMITED)
        return false;
    uint64_t total = end - start, private = total;
    uintptr_t root = t->proc->mm->space.root;
    for (struct region *r = *regions_of(root); r; r = r->next) {
        if (r->root != root)
            continue;
        uintptr_t lo = r->start > start ? r->start : start, hi = r->end < end ? r->end : end;
        uint64_t size = r->end - r->start - (lo < hi ? hi - lo : 0);
        total += size;
        if (!r->file && (r->kind == HEAP || r->kind == MAPPING))
            private += size;
    }
    return total > as || private > heap;
}

// Called for each thread group on the timer tick.
void limit_cpu(struct task *t)
{
    uint64_t *soft = &t->proc->limits[LIMIT_CPU][0], hard = t->proc->limits[LIMIT_CPU][1];
    if (*soft == UNLIMITED && hard == UNLIMITED)
        return;
    uint64_t used = (t->proc->user_ns + t->proc->system_ns) / 1000000000;
    if (used >= hard)
        signal_send(t, (struct siginfo){.signo = 9, .code = 128});
    else if (used >= *soft) {
        signal_send(t, (struct siginfo){.signo = 24, .code = 128});
        *soft = used + 1; // once a second until the hard limit, as Linux does
    }
}
