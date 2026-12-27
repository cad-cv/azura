// System calls that need no kernel lock or only a share of it. fast_call runs
// them straight from the vector, fast_shared again after a wait for the lock.
// A declined call leaves the work for ordinary dispatch.
#include <kernel/sysno.h>
#include <kernel/fast.h>
#include <kernel/disk.h>
#include <kernel/driver.h>
#include <kernel/mount.h>
#include <kernel/notify.h>
#include <kernel/pipe.h>
#include <kernel/signal.h>
#include <kernel/smp.h>
#include <kernel/timer.h>

#define LONGEST (256UL * 1024) // a sharer holds off everyone who needs the lock
#define VECTORS 8
#define SAMPLE 64

// Nobody else may want anything from the task before it returns to EL0. A read
// or write that slept is about to start over.
static inline bool plain(struct task *t, uint64_t nr)
{
    return !t->trace.tracer && !t->trace.phase && !t->trace.seccomp && !halted_task(t) &&
           (t->sleeping == NONE ||
            (t->sleeping == RETRY && (nr == SYS_read || nr == SYS_write) && !t->bad_buffer && !t->bad_fd) ||
            (t->sleeping == CHILD && nr == SYS_wait4)) &&
           !t->progress && !t->deadline && !(pending(t) & ~t->sigmask) && !power_caller;
}

bool fast_plain(struct task *t, uint64_t nr)
{
    return plain(t, nr);
}

#define BIT(nr) (1UL << (nr) % 64)
static const uint64_t unnumbered[8] = {[1] = BIT(SYS_set_robust_list) | BIT(SYS_clock_gettime),
                                       [2] = BIT(SYS_rt_sigaction) | BIT(SYS_rt_sigprocmask) | BIT(SYS_umask)};

// These read only what the caller itself or a single store changes. For the
// other CPUs this one is still in EL0: evict and cpu_quiesce wait for it.
static bool alone(struct task *t, uint64_t *a)
{
    // Inside other namespaces the numbers need a translation.
    if (!(unnumbered[a[8] / 64] & BIT(a[8])) && (pidns_of(t) != &init_pidns || t->user != &init_userns))
        return false;
    switch (a[8]) {
    case SYS_getpid: a[0] = t->proc->pid; return true;
    case SYS_getppid: a[0] = t->proc->ppid; return true;
    case SYS_getuid: a[0] = t->uid; return true;
    case SYS_geteuid: a[0] = t->euid; return true;
    case SYS_getgid: a[0] = t->gid; return true;
    case SYS_getegid: a[0] = t->egid; return true;
    case SYS_gettid: a[0] = t->tid; return true;
    case SYS_clock_gettime: {
        uint64_t ns;
        if ((unsigned)a[0] > 11 || (int)a[0] == 2 || (int)a[0] == 3 || clock_read(t, a[0], &ns))
            return false;
        struct timespec ts = ns_timespec(ns);
        if (!user_fast(&t->proc->mm->space, a[1], &ts, sizeof ts, true))
            return false;
        a[0] = 0;
        return true;
    }
    default: return task_alone(t, a);
    }
}

static const uint64_t shareable[8] = { // for shared
    BIT(SYS_fcntl) | BIT(SYS_faccessat) | BIT(SYS_lseek) | BIT(SYS_read),
    BIT(SYS_write) | BIT(SYS_readv) | BIT(SYS_pread64) | BIT(SYS_newfstatat) | BIT(SYS_fstat) | BIT(SYS_futex),
    [4] = BIT(SYS_statx), [6] = BIT(SYS_faccessat2)};
static const uint64_t simple[8] = { // for alone
    [1] = BIT(SYS_set_tid_address) | BIT(SYS_set_robust_list) | BIT(SYS_clock_gettime),
    [2] = BIT(SYS_rt_sigaction) | BIT(SYS_rt_sigprocmask) | BIT(SYS_getpgid) | BIT(SYS_getsid) | BIT(SYS_umask) |
          BIT(SYS_getpid) | BIT(SYS_getppid) | BIT(SYS_getuid) | BIT(SYS_geteuid) | BIT(SYS_getgid) | BIT(SYS_getegid) |
          BIT(SYS_gettid)};

struct vec { uintptr_t base; size_t len; };

static bool regular(struct file *f)
{
    struct inode *n = f->entry ? f->entry->node : NULL;
    return n && TYPE(f->entry) == REG && n->device == NORMAL && n->sb && !synthetic(n) && !n->show;
}

static bool file_read(struct task *t, struct file *f, const struct vec *v, unsigned count, long *pos, long *result)
{
    struct inode *n = f->entry->node;
    // Sharers publish the blocks and pages of a longer file before its size.
    size_t start = *pos, at = start, size = __atomic_load_n(&n->size, __ATOMIC_ACQUIRE),
           left = at < size ? size - at : 0;
    if (notify_active() || access_due(f->entry, f->flags, (realtime_offset() + this_cpu()->resumed) / SECOND))
        return false;
    // A write that is under way or came in between would leave a mixture.
    for (unsigned tries = 0, seq;; tries++) {
        seq = inode_look(n);
        bool even = !(seq & 1);
        size_t rest = left;
        at = start;
        for (unsigned i = 0; even && rest && i < count; i++) {
            size_t len = v[i].len < rest ? v[i].len : rest;
            if (!(n->ext ? disk_read_fast(&t->proc->mm->space, n, v[i].base, len, at)
                         : chunk_read_fast(&t->proc->mm->space, n, v[i].base, len, at)))
                return false;
            at += len;
            rest -= len;
        }
        if (inode_seen(n, seq))
            break;
        if (tries == 1000)
            return false;
        cpu_relax();
    }
    if (n->ext && at > start)
        disk_was_read(n, start, at);
    *pos = at;
    *result = at - start;
    return true;
}

static bool transfer(struct task *t, uint64_t *a)
{
    struct file *f = getfile(t, a[0]);
    bool write = a[8] == SYS_write;
    if (!f || (f->flags & (PATH_ONLY | DIRECT)) || (f->flags & 3) == 3 || (f->flags & 3) == (write ? 0u : 1u))
        return false;
    struct vec v[VECTORS] = {{a[1], a[2]}};
    unsigned count = 1;
    if (a[8] == SYS_readv) {
        count = a[2];
        if (!count || a[2] > VECTORS || !user_fast(&t->proc->mm->space, a[1], v, count * sizeof *v, false))
            return false;
    }
    size_t total = 0;
    for (unsigned i = 0; i < count; i++) {
        if (v[i].len > LONGEST)
            return false;
        total += v[i].len;
    }
    if (!total || total > LONGEST)
        return false;
    long result;
    if (f->pipe) {
        if (f->entry || count > 1 || a[8] == SYS_pread64 || notify_active() ||
            !pipe_fast(&t->proc->mm->space, f, v->base, v->len, write, &result))
            return false;
    } else if (write || !regular(f) || disk_owner)
        return f->counter && (a[8] == SYS_read || write) && event_shared(t, a, f);
    else if (a[8] == SYS_pread64) {
        long pos = a[3];
        if (pos < 0 || !file_read(t, f, v, count, &pos, &result))
            return false;
    } else {
        if (!file_claim(f))
            return false;
        bool ok = file_read(t, f, v, count, &f->pos, &result);
        file_unclaim(f);
        if (!ok)
            return false;
    }
    a[0] = result;
    t->sleeping = NONE;
    return true;
}

static bool seek(struct task *t, uint64_t *a)
{
    struct file *f = getfile(t, a[0]);
    if (!f || (f->flags & PATH_ONLY) || !regular(f) || disk_owner || a[2] > 2 || !file_claim(f))
        return false;
    long off, base = a[2] == 2 ? (long)f->entry->node->size : a[2] ? f->pos : 0;
    bool bad = __builtin_add_overflow(base, (long)a[1], &off) || off < 0;
    if (!bad)
        f->pos = off;
    file_unclaim(f);
    a[0] = bad ? -EINVAL : off;
    return true;
}

// fstat, newfstatat, statx, faccessat and faccessat2
static bool inquire(struct task *t, uint64_t *a)
{
    struct space *s = &t->proc->mm->space;
    struct dentry *d;
    struct mount *m;
    if (disk_owner)
        return false;
    if (a[8] == SYS_fstat) {
        struct file *f = getfile(t, a[0]);
        d = f ? f->entry : NULL;
        if (!d)
            return false;
    } else {
        char path[256];
        unsigned flags = a[8] == SYS_newfstatat || a[8] == SYS_faccessat2 ? a[3] : a[8] == SYS_statx ? a[2] : 0;
        bool check = a[8] == SYS_faccessat || a[8] == SYS_faccessat2;
        if ((flags & ~(check ? 0x100u : a[8] == SYS_statx ? 0x6900u : 0x900u)) || (check && (a[2] & ~5UL)) ||
            !user_fast_string(s, path, a[1], sizeof path) || !*path)
            return false;
        struct access_creds saved = {0};
        if (check)
            saved = cred_real(t);
        struct spot at;
        int err = resolve_fast(t, a[0], path, !(flags & 0x100), &d, &m, &at);
        if (check) {
            if (!err)
                err = d->node->sb->kind == PROCFS || ((a[2] & 1) && m && (m->flags & M_NOEXEC)) ? 1
                      : fs_access(t, d->node, a[2])                                             ? 0
                                                                                                : -EACCES;
            cred_restore(t, saved);
        }
        if (err > 0)
            return false;
        if (err || check) {
            a[0] = err;
            return true;
        }
    }
    struct inode *n = d->node;
    if (synthetic(n) || n->device == CDEV || n->show)
        return false;
    char st[256];
    size_t size;
    for (unsigned tries = 0, seq;; tries++) { // until no other sharer changed it meanwhile
        seq = inode_look(n);
        size = attributes_fill(t, d, a[8] == SYS_statx, st);
        if (inode_seen(n, seq))
            break;
        if (tries == 100)
            return false;
        cpu_relax();
    }
    if (!user_fast(s, a[a[8] == SYS_fstat ? 1 : a[8] == SYS_newfstatat ? 2 : 4], st, size, true))
        return false;
    a[0] = 0;
    return true;
}

// F_GETFD and F_GETFL
static bool describe(struct task *t, uint64_t *a)
{
    struct file *f = getfile(t, a[0]);
    unsigned fd = a[0];
    if (!f || disk_owner || (a[1] != 1 && a[1] != 3))
        return false;
    a[0] = a[1] == 3 ? f->flags : t->proc->cloexec[fd / 64] >> (fd % 64) & 1;
    return true;
}

static bool shared(struct task *t, uint64_t *a)
{
    if (a[0] == (uint64_t)LENT)
        return false;
    switch (a[8]) {
    case SYS_epoll_ctl: case SYS_epoll_pwait: return epoll_shared(t, a);
    case SYS_fcntl: return describe(t, a);
    case SYS_lseek: return seek(t, a);
    case SYS_read: case SYS_write: case SYS_readv: case SYS_pread64: return transfer(t, a);
    case SYS_futex: return futex_fast(t, a);
    default: return inquire(t, a);
    }
}

// Without a clock at both ends of every call, a sample stands for the others.
static bool timed(struct cpu *c, bool (*call)(struct task *, uint64_t *), struct frame *f)
{
    if (++c->calls % SAMPLE)
        return call(c->current, f->x);
    uint64_t start = monotonic_ns();
    bool done = call(c->current, f->x);
    if (done)
        c->fast_ns += (monotonic_ns() - start) * SAMPLE;
    return done;
}

// Runs on the task's stack with only the general registers saved, IRQs masked
// and the page tables of the task still in place. True goes back to EL0.
bool fast_call(struct frame *f)
{
    struct cpu *c = this_cpu();
    uint64_t esr = frame_syndrome(f, NULL);
    c->retry = false;
    c->stuck = NULL;
    uint64_t nr = f->x[8];
    if (esr != 0x56000000 || nr >= 512)
        return false;
    // With one CPU and IRQs masked nobody can run alongside a watch edit,
    // delivery or counter transfer. These calls never sleep or wake tasks.
    if (!((shareable[nr / 64] | simple[nr / 64]) & BIT(nr))) {
        if (!((nr == SYS_epoll_ctl && (int)f->x[1] == 3) || (nr == SYS_epoll_pwait && !f->x[4])))
            return false;
        if (cpu_count == 1)
            return c->current && plain(c->current, nr) && timed(c, epoll_fast, f);
    }
    if (!c->current || !plain(c->current, nr))
        return false;
    if (simple[nr / 64] & BIT(nr))
        return timed(c, alone, f);
    if (nr == SYS_futex && !(f->x[1] & ~384UL)) // FUTEX_WAIT only reads a word
        return timed(c, futex_fast, f);
    // Before paying for a share, only inspect a stable descriptor table.
    if (nr >= SYS_lseek && nr <= SYS_pread64 && (c->current->proc->refs == 1 || cpu_count == 1)) {
        struct file *file = getfile(c->current, f->x[0]);
        if (!file)
            return false;
        if (file->pipe ? nr == SYS_write && !pipe_calm(file->pipe, true) : nr == SYS_write || !regular(file)) {
            if (!file->counter || (nr != SYS_read && nr != SYS_write))
                return false;
            if (cpu_count == 1)
                return timed(c, event_fast, f);
        }
    }
    if (!cpu_share(c)) {
        c->retry = true;
        return false;
    }
    // With IRQs masked nothing changes on a single CPU.
    bool done = (cpu_count == 1 || plain(c->current, nr)) && timed(c, shared, f);
    cpu_unshare(c);
    c->retry = c->stuck; // sleeping needs the whole frame, so from cpu_enter
    return done;
}

// The lock was busy before. Now the task can be evicted, so wait for all who
// came earlier and try again. Joining the queue would make the next sharer
// find the lock busy as well, and so on.
unsigned fast_shared(struct cpu *c, struct frame *f)
{
    for (unsigned i = 0; c->retry && i < 4; i++) {
        if (!cpu_share_wait(c))
            continue;
        c->retry = false;
        c->stuck = NULL;
        bool done = false;
        if (c->current && plain(c->current, f->x[8])) {
            cpu_attach(c, c->root); // copies count as EL0, so nobody frees what they use
            done = timed(c, shared, f);
            if (!done)
                __atomic_store_n(&c->user, 0, __ATOMIC_RELEASE);
        }
        if (c->stuck && !done)
            return handoff(c, f);
        if (done)
            user_attach(c->root);
        cpu_unshare(c);
        return done ? ENTER_DONE : ENTER_LOCKED;
    }
    return ENTER_LOCKED;
}
