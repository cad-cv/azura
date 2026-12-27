// io_uring system calls: uring_setup and uring_enter, plus the mapped rings.
// EL0 may change ring memory at any time, so the kernel keeps its own indices,
// publishes copies and bounds everything it reads.
#include <kernel/disk.h>
#include <kernel/signal.h>
#include <kernel/smp.h>
#include <kernel/uring.h>

#define MAX_ENTRIES 32768u
struct ring *uring_rings;

struct offsets { unsigned word[8]; uint64_t user_addr; };
struct params {
    unsigned sq_entries, cq_entries, flags, cpu, idle, features, wq_fd, resv[3];
    struct offsets sq, cq;
};
_Static_assert(sizeof(struct params) == 120, "io_uring_params");

unsigned *uring_word(struct ring *r, unsigned at)
{
    return (unsigned *)chunk_fill(r->rings->node, at);
}

// Filled at once and never punched, so that uring_word cannot fail.
struct dentry *uring_memory(size_t size)
{
    size = (size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    struct dentry *d = shared_memory(size);
    if (!d)
        return NULL;
    d->node->pinned = true;
    for (size_t pos = 0; pos < size; pos += PAGE_SIZE)
        if (!chunk_fill(d->node, pos)) {
            release(d);
            return NULL;
        }
    return d;
}

static void destroy(struct ring *r)
{
    release(r->rings);
    release(r->sqes);
    kfree(r->table);
    kfree(r);
}

static struct ring *allocate(struct params *p)
{
    struct ring *r = kmalloc(sizeof *r);
    if (!r)
        return NULL;
    *r = (struct ring){.flags = p->flags, .sq_entries = p->sq_entries, .cq_entries = p->cq_entries,
                       .array = CQES + p->cq_entries * sizeof(struct cqe)};
    r->spill_end = &r->spill;
    r->rings = uring_memory(r->array + (p->flags & SETUP_NO_ARRAY ? 0 : p->sq_entries * 4));
    r->sqes = uring_memory(p->sq_entries * sizeof(struct sqe));
    unsigned buckets = p->cq_entries < 64 ? 16 : p->cq_entries < 4096 ? p->cq_entries / 4 : 1024;
    if ((r->table = kmalloc(buckets * sizeof *r->table)))
        memset(r->table, 0, buckets * sizeof *r->table);
    r->table_mask = buckets - 1;
    if (!r->rings || !r->sqes || !r->table) {
        destroy(r);
        return NULL;
    }
    *uring_word(r, SQ_MASK) = p->sq_entries - 1;
    *uring_word(r, CQ_MASK) = p->cq_entries - 1;
    *uring_word(r, SQ_ENTRIES) = p->sq_entries;
    *uring_word(r, CQ_ENTRIES) = p->cq_entries;
    return r;
}

static unsigned round_entries(unsigned n)
{
    unsigned size = 1;
    while (size < n)
        size *= 2;
    return size;
}

long uring_setup(struct task *t, uint64_t *a)
{
    struct params p;
    struct space *s = &t->proc->mm->space;
    if (copy_from_user(s, &p, a[1], sizeof p))
        return -EFAULT;
    if (p.resv[0] || p.resv[1] || p.resv[2])
        return -EINVAL;
    // CQSIZE, CLAMP, R_DISABLED, SUBMIT_ALL, COOP_TASKRUN, TASKRUN_FLAG,
    // SINGLE_ISSUER, DEFER_TASKRUN, NO_SQARRAY, IOPOLL, SQPOLL, SQ_AFF and
    // ATTACH_WQ.
    if (p.flags & ~0x133ffu)
        return -EINVAL;
    if (p.flags & 0x20) { // there is only one worker to share
        struct file *f = getfile(t, p.wq_fd);
        if (!f || !f->uring)
            return f ? -EINVAL : -ENXIO;
    }
    if (p.flags & SETUP_SQPOLL ? p.flags & 0x2300 || ((p.flags & 4) && p.cpu >= cpu_count) : p.flags & 4)
        return -EINVAL;
    if (((p.flags & 0x200) && !(p.flags & 0x2100)) || ((p.flags & 0x2000) && !(p.flags & SETUP_SINGLE)))
        return -EINVAL;
    unsigned entries = a[0];
    bool clamp = p.flags & 16;
    if (!entries || (entries > MAX_ENTRIES && !clamp))
        return -EINVAL;
    p.sq_entries = round_entries(entries > MAX_ENTRIES ? MAX_ENTRIES : entries);
    if (p.flags & 8) {
        if (!p.cq_entries || (p.cq_entries > 2 * MAX_ENTRIES && !clamp))
            return -EINVAL;
        p.cq_entries = round_entries(p.cq_entries > 2 * MAX_ENTRIES ? 2 * MAX_ENTRIES : p.cq_entries);
        if (p.cq_entries < p.sq_entries)
            return -EINVAL;
    } else
        p.cq_entries = 2 * p.sq_entries;
    // SINGLE_MMAP, NODROP, SUBMIT_STABLE, RW_CUR_POS, CUR_PERSONALITY,
    // FAST_POLL, POLL_32BITS, SQPOLL_NONFIXED, EXT_ARG, CQE_SKIP and LINKED_FILE.
    p.features = 0x19ff;
    p.sq = (struct offsets){{SQ_HEAD, SQ_TAIL, SQ_MASK, SQ_ENTRIES, SQ_FLAGS, SQ_DROPPED,
                             p.flags & SETUP_NO_ARRAY ? 0 : CQES + p.cq_entries * sizeof(struct cqe), 0}, 0};
    p.cq = (struct offsets){{CQ_HEAD, CQ_TAIL, CQ_MASK, CQ_ENTRIES, CQ_OVERFLOW, CQES, CQ_FLAGS, 0}, 0};
    struct ring *r = allocate(&p);
    if (!r)
        return -ENOMEM;
    int fd = install(t, NULL, 2 | CLOEXEC);
    if (fd < 0) {
        destroy(r);
        return fd;
    }
    if (copy_to_user(s, a[1], &p, sizeof p)) {
        close_fd(t, fd);
        destroy(r);
        return -EFAULT;
    }
    r->file = getfile(t, fd);
    r->file->uring = r;
    r->file->edges = &r->edges;
    if ((p.flags & SETUP_SINGLE) && !(p.flags & SETUP_DISABLED))
        r->submitter = t;
    r->next = uring_rings;
    uring_rings = r;
    if (p.flags & SETUP_SQPOLL) {
        r->sq_owner = t->proc->head;
        r->idle = (p.idle ? p.idle : 1000) * 1000000UL;
        uring_flags(r);
        if (!(p.flags & SETUP_DISABLED))
            uring_sq_wake(r);
    }
    return fd;
}

struct dentry *uring_map(struct file *f, uint64_t *offset)
{
    uint64_t at = *offset;
    *offset = 0;
    if ((at & 0xf8000000) == 0x80000000 && !(at >> 32))
        return uring_group_map(f->uring, at);
    return at == 0 || at == 0x8000000 ? f->uring->rings : at == 0x10000000 ? f->uring->sqes : NULL;
}

static unsigned ready(struct ring *r)
{
    unsigned n = r->cq_tail - __atomic_load_n(uring_word(r, CQ_HEAD), __ATOMIC_ACQUIRE);
    return n > r->cq_entries ? r->cq_entries : n;
}

int uring_events(struct file *f)
{
    struct ring *r = f->uring;
    unsigned queued = __atomic_load_n(uring_word(r, SQ_TAIL), __ATOMIC_ACQUIRE) - r->sq_head;
    return (ready(r) || r->spill ? 1 : 0) | (queued < r->sq_entries ? 4 : 0);
}

int uring_import(struct task *t, void *to, uintptr_t from, size_t len)
{
    int err = 0;
    for (unsigned tries = 0; tries < 32; tries++) {
        if (!copy_from_user(&t->proc->mm->space, to, from, len))
            return 0;
        err = fault_park(t, from, len, 1);
        if (err == -EFAULT)
            return err;
    }
    return err ? err : -ENOMEM;
}

// Drop a reference as close does, so that unreachable sockets go too.
void uring_put(struct file *f)
{
    bool socket = f->socket != NULL;
    file_put(f);
    if (socket)
        unix_collect();
}

// The last descriptor is gone. Mappings keep the memory alive on their own.
void uring_close(struct file *f)
{
    struct ring *r = f->uring;
    struct ring **p = &uring_rings;
    while (*p != r)
        p = &(*p)->next;
    *p = r->next;
    f->uring = NULL;
    uring_drop(r);
    wake_all(&r->wait);
    uring_drop_files(r);
    uring_drop_buffers(r);
    uring_drop_groups(r);
    if (r->eventfd)
        uring_put(r->eventfd);
    while (r->spill) {
        struct overflow *o = r->spill;
        r->spill = o->next;
        kfree(o);
    }
    destroy(r);
}

// Import the wait arguments again on every replay. Requests have been taken
// by now, so nothing here may fail for lack of a page.
static long arguments(struct task *t, uint64_t *a)
{
    struct { uint64_t mask; unsigned size, min_wait; uint64_t ts; } arg = {a[4], a[5], 0, 0};
    int err;
    if (a[3] & 8) { // EXT_ARG
        if (a[5] != sizeof arg)
            return -EINVAL;
        if ((err = uring_import(t, &arg, a[4], sizeof arg)))
            return err;
        if (arg.min_wait)
            return -EINVAL;
    }
    if (arg.mask) {
        uint64_t mask;
        if (arg.size != 8)
            return -EINVAL;
        if ((err = uring_import(t, &mask, arg.mask, 8)))
            return err;
        signal_mask(t, mask);
    }
    if (arg.ts && !t->deadline) {
        long ts[2];
        if ((err = uring_import(t, ts, arg.ts, sizeof ts)))
            return err;
        if (ts[0] < 0 || (unsigned long)ts[1] >= 1000000000)
            return -EINVAL;
        uint64_t start = uring_now() + ts[1];
        t->deadline = (uint64_t)ts[0] > (UINT64_MAX - start) / 1000000000 ?
            UINT64_MAX : start + ts[0] * 1000000000UL;
    }
    return 0;
}

// progress holds the requests taken so far, and SUBMITTED once that is over.
// The upper bits are the timeouts seen when the wait began.
#define SUBMITTED (1UL << 32)
#define WAITING_FOR (1UL << 33)
static long enter(struct task *t, struct file *f, uint64_t *a)
{
    unsigned want = a[1], flags = a[3];
    if (flags & ~15u)
        return -EINVAL;
    if (!f)
        return -EBADF;
    struct ring *r = f->uring;
    if (!r)
        return -EOPNOTSUPP;
    if (r->flags & SETUP_DISABLED)
        return -EBADFD;
    if (want && r->submitter && r->submitter != t)
        return -EEXIST;
    if (r->flags & SETUP_SQPOLL) {
        if (r->sq_dead)
            return -EOWNERDEAD;
        if (flags & 2)
            uring_sq_wake(r);
        if ((flags & 4) && r->polling &&
            __atomic_load_n(uring_word(r, SQ_TAIL), __ATOMIC_ACQUIRE) - r->sq_head >= r->sq_entries) {
            sleep_on(t, &r->wait, 0);
            return 0;
        }
        if (!(t->progress & SUBMITTED))
            t->progress = SUBMITTED | want; // not by us
    }
    if (!(t->progress & SUBMITTED)) {
        bool yield = false;
        long n = want > (unsigned)t->progress ?
            uring_submit(r, t, want - (unsigned)t->progress, &yield) : 0;
        if (n < 0 && !t->progress)
            return n;
        t->progress += n > 0 ? n : 0;
        if (yield)
            return PENDING;
        t->progress |= SUBMITTED;
    }
    // A timeout that ends also ends the wait, however many completions it is for.
    if (!(t->progress & WAITING_FOR))
        t->progress |= WAITING_FOR | (uint64_t)r->timeouts << 34;
    uring_scan(r, t->proc);
    long result = (unsigned)t->progress;
    if ((flags & 1) && result == want) {
        uring_flush(r);
        unsigned least = a[2] < r->cq_entries ? a[2] : r->cq_entries;
        long err = arguments(t, a);
        if ((r->flags & SETUP_DEFER) && r->submitter != t)
            err = -EEXIST;
        bool expired = ((uint64_t)r->timeouts << 34) != (t->progress & -(1UL << 34));
        if (!err && ready(r) < least && !expired) {
            if (t->deadline && uring_now() >= t->deadline)
                err = -ETIME;
            else
                sleep_on(t, &r->wait, t->deadline);
        }
        if (!result)
            result = err;
    }
    return result;
}

void uring_leave(struct task *t)
{
    struct file *f = t->entered;
    t->entered = NULL;
    if (f)
        file_put(f);
}

// The first pass takes a reference and the last one drops it. The ring so
// survives a close by another thread, and a new file with the same number is
// not mistaken for it when the call replays.
long uring_enter(struct task *t, uint64_t *a)
{
    if (!t->entered && (t->entered = getfile(t, a[0])))
        t->entered->refs++;
    long result = enter(t, t->entered, a);
    if (t->state != WAITING && result != PENDING)
        uring_leave(t);
    return result;
}
