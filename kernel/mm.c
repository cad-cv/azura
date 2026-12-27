// Shared address space lifetime and sleeping syscall buffers. mm_changed flags
// lost access before resuming a call.
#include <kernel/sysno.h>
#include <kernel/unix.h>
#include <kernel/signal.h>
#include <kernel/disk.h>
#include <kernel/ref.h>
#include <kernel/share.h>
#include <kernel/smp.h>

// Calls may still look at an image after its last user, so none is ever freed.
// Every CPU keeps those that it gave up last, the others look there at the end.
static struct pool { struct image image; struct pool *next; } first[128];
static struct { struct spin lock; struct pool *head; } __attribute__((aligned(64))) pools[MAX_CPUS];
static unsigned handed; // of the first
static struct image empty;

static struct pool *take(unsigned id)
{
    if (!__atomic_load_n(&pools[id].head, __ATOMIC_RELAXED))
        return NULL;
    spin_lock(&pools[id].lock, RANK_MAPS);
    struct pool *p = pools[id].head;
    if (p)
        __atomic_store_n(&pools[id].head, p->next, __ATOMIC_RELAXED);
    spin_unlock(&pools[id].lock);
    return p;
}

// Each process owns one reference, including a vfork borrower.
struct image *new_image(struct image source)
{
    struct pool *p = take(this_cpu()->id);
    unsigned n;
    if (!p && __atomic_load_n(&handed, __ATOMIC_RELAXED) < sizeof first / sizeof *first &&
             (n = __atomic_fetch_add(&handed, 1, __ATOMIC_RELAXED)) < sizeof first / sizeof *first)
        p = &first[n];
    for (unsigned i = 0; !p && i < cpu_count; i++)
        p = take(i);
    if (!p && !(p = kmalloc(sizeof *p)))
        return NULL;
    memcpy(&p->image, &source, sizeof source);
    p->image.users = 1;
    p->image.busy = false;
    return &p->image;
}

// After the last task.
void images_free(void)
{
    for (unsigned i = 0; i < cpu_count; i++) {
        for (struct pool *p = pools[i].head, *next; p; p = next) {
            next = p->next;
            if (p < first || p >= first + sizeof first / sizeof *first)
                kfree(p);
        }
        pools[i].head = NULL;
    }
    handed = 0;
}

void lose_image(struct image *mm)
{
    struct pool *p = (struct pool *)mm;
    unsigned id = this_cpu()->id;
    mm->users = 0;
    spin_lock(&pools[id].lock, RANK_MAPS);
    p->next = pools[id].head;
    __atomic_store_n(&pools[id].head, p, __ATOMIC_RELAXED);
    spin_unlock(&pools[id].lock);
}

static void free_image(void *mm)
{
    space_free(&((struct image *)mm)->space);
    lose_image(mm);
}

// The last user is alone with the image, ref_drop left it counted.
void put_image(struct image *mm)
{
    if (mm == &empty || !ref_drop(&mm->users))
        return;
    if (cpu_exclusive() || space_plain())
        free_image(mm);
    else
        share_later(free_image, mm);
}

// EL1 runs under the kernel lock with IRQs masked. Contention would mean a nested
// acquisition or a lock held over a context switch. Never spin here.
// Pin the original image even if exit or exec detaches it from its owner.
struct image *mm_lock(struct task *t)
{
    struct image *mm = t->proc->mm;
    if (mm->busy)
        __builtin_trap();
    mm->busy = true;
    ref_get(&mm->users);
    return mm;
}

void mm_unlock(struct image *mm)
{
    mm->busy = false;
    put_image(mm);
}

void leave_image(struct task *t)
{
    struct image *mm = t->proc->mm;
    t->proc->mm = &empty; // sharers that look for a task may still read the old one
    t->clear_tid = 0;
    put_image(mm);
}

void drop_image(struct task *t)
{
    struct task *lender = t->proc->lender;
    if (lender) {
        lender->vfork_wait = false;
        task_ready(lender);
        lender->trace.released = t->proc->pid;
        t->proc->lender = NULL;
    }
    leave_image(t);
}

struct change { uintptr_t lo, hi; unsigned prot; };

static bool lost(struct change c, uintptr_t p, size_t len, bool write)
{
    // A writable EL0 page also permits reads. Replacement loses both.
    if (!p || !len || p >= c.hi || (c.prot & (write ? 2 : 3)))
        return false;
    return p >= c.lo || len > c.lo - p;
}

// 1 if the memory is gone. -1 if it only has to be loaded, then nothing is
// lost, because the call reads it again.
static int unreadable(struct task *t, void *dst, uintptr_t p, size_t len)
{
    struct task *caller = this_cpu()->current;
    uintptr_t cold = caller ? caller->cold : 0;
    if (caller)
        caller->cold = 0;
    int err = copy_from_user(&t->proc->mm->space, dst, p, len) ? copy_cold() ? -1 : 1 : 0;
    if (caller)
        caller->cold = cold;
    return err;
}

static bool vectors_lost(struct task *t, struct change c, uintptr_t addr, size_t n, bool write)
{
    struct vector v;
    if (n > 1024 || lost(c, addr, n * sizeof v, false))
        return true;
    for (size_t i = 0; i < n; i++) {
        int err = unreadable(t, &v, addr + i * sizeof v, sizeof v);
        if (err > 0 || (!err && lost(c, v.base, v.len, write)))
            return true;
    }
    return false;
}

static bool address_lost(struct task *t, struct change c, uintptr_t addr, uintptr_t len)
{
    unsigned size;
    if (!addr || lost(c, len, 4, true))
        return addr;
    int err = unreadable(t, &size, len, 4);
    return err ? err > 0 : lost(c, addr, size, true);
}

static bool io_lost(struct task *t, struct change c, uint64_t *a)
{
    switch (a[8]) {
    case SYS_fcntl: return lost(c, a[2], 32, false);
    case SYS_pread64: case SYS_pwrite64: return lost(c, a[1], a[2], a[8] == SYS_pread64);
    case SYS_read: case SYS_write: return lost(c, a[1], a[2], a[8] == SYS_read);
    case SYS_sendfile: return a[2] && lost(c, a[2], 8, true);
    case SYS_splice: return (a[1] && lost(c, a[1], 8, true)) || (a[3] && lost(c, a[3], 8, true));
    case SYS_vmsplice: { // the end of the pipe decides the direction
        struct file *f = getfile(t, a[0]);
        return vectors_lost(t, c, a[1], a[2], f && !(f->flags & 3));
    }
    case SYS_preadv2: case SYS_pwritev2:
        return vectors_lost(t, c, a[1], a[2], a[8] == SYS_preadv2);
    case SYS_readv: case SYS_writev: case SYS_preadv: case SYS_pwritev:
        return vectors_lost(t, c, a[1], a[2], a[8] == SYS_readv || a[8] == SYS_preadv);
    case SYS_connect: return lost(c, a[1], (unsigned)a[2], false);
    case SYS_accept: case SYS_accept4: return address_lost(t, c, a[1], a[2]);
    case SYS_sendto: return lost(c, a[1], a[2], false) || lost(c, a[4], (unsigned)a[5], false);
    case SYS_recvfrom: return lost(c, a[1], a[2], true) || address_lost(t, c, a[4], a[5]);
    case SYS_sendmsg: case SYS_recvmsg: {
        struct msg h;
        bool out = a[8] == SYS_recvmsg;
        if (lost(c, a[1], sizeof h, out))
            return true;
        int err = unreadable(t, &h, a[1], sizeof h);
        return err ? err > 0 : lost(c, h.name, h.namelen, out) || lost(c, h.control, h.space, out) ||
            vectors_lost(t, c, h.iov, h.count, out);
    }
    case SYS_recvmmsg: case SYS_sendmmsg: {
        uint64_t one[9];
        batch_args(t, a, one);
        return lost(c, one[1], 64, true) || io_lost(t, c, one);
    }
    default: return false;
    }
}

static bool poll_lost(struct task *t, struct change c, uint64_t *a)
{
    if (a[8] == SYS_io_uring_enter) // io_uring_enter imports its arguments again
        return false;
    if (a[8] == SYS_ppoll)
        return lost(c, a[0], a[1] * 8, true) || lost(c, a[3], 8, false);
    if (a[8] != SYS_pselect6) // epoll_pwait or epoll_pwait2
        return lost(c, a[1], (size_t)(int)a[2] * 16, true) || lost(c, a[4], 8, false);
    for (int i = 1; a[0] && i <= 3; i++)
        if (lost(c, a[i], a[0] > NFILE ? NFILE / 8 : ((a[0] + 63) / 64) * 8, true))
            return true;
    uintptr_t pair[2];
    if (!a[5] || lost(c, a[5], sizeof pair, false))
        return a[5];
    int err = unreadable(t, pair, a[5], sizeof pair);
    return err ? err > 0 : lost(c, pair[0], 8, false);
}

static bool buffer_lost(struct task *t, struct change c)
{
    uint64_t *a = t->saved->x;
    switch (t->sleeping) {
    case RETRY: return io_lost(t, c, a);
    case POLLING: return poll_lost(t, c, a);
    case FUTEX: return lost(c, t->key.va, 4, false);
    case CHILD:
        if (a[8] == SYS_waitid)
            return lost(c, a[2], 28, true) || lost(c, a[4], 18 * 8, true);
        return lost(c, a[1], 4, true) || lost(c, a[3], 18 * 8, true);
    case SIGWAIT: return lost(c, a[1], sizeof(struct siginfo), true);
    case DELAY: return lost(c, a[8] == SYS_nanosleep ? a[1] : a[1] ? 0 : a[3], 16, true);
    default: return false;
    }
}

// buffer_lost would have to read more of user memory for this one.
static bool nested(const struct task *t)
{
    const uint64_t *a = t->saved->x;
    if (t->sleeping == POLLING)
        return a[8] == SYS_pselect6 && a[5];
    if (t->sleeping != RETRY)
        return false;
    switch (a[8]) {
    case SYS_readv:
    case SYS_writev:
    case SYS_preadv:
    case SYS_pwritev:
    case SYS_vmsplice:
    case SYS_accept:
    case SYS_recvfrom:
    case SYS_sendmsg:
    case SYS_recvmsg:
    case SYS_accept4:
    case SYS_recvmmsg:
    case SYS_sendmmsg:
    case SYS_preadv2: case SYS_pwritev2: return true;
    default: return false;
    }
}

// For a sharer that is about to take memory away from its own process, holding
// the lock of the space. False if mm_changed might find a sleeper. One that goes
// to sleep at this moment does so after the change, as far as anybody can tell:
// its call starts over and looks at the memory again. Tasks may come and go
// meanwhile, but their memory and saved frames stay, and new ones do not sleep.
bool mm_unused(struct task *me, uintptr_t start, uintptr_t end, unsigned prot)
{
    struct image *mm = me->proc->mm;
    struct change c = {start, end, prot};
    if (disk_owner && disk_owner->proc->mm == mm)
        return false;
    if (start >= end || (prot & 2) || (me->proc->refs == 1 && __atomic_load_n(&mm->users, __ATOMIC_RELAXED) == 1))
        return true;
    TASK_EACH(i) {
        struct task *t = processes[i];
        if (!t || t == me || !t->saved || !t->proc || t->proc->mm != mm)
            continue;
        enum sleep_kind how = __atomic_load_n(&t->sleeping, __ATOMIC_ACQUIRE);
        if (how != NONE && !t->bad_buffer && (nested(t) || buffer_lost(t, c)))
            return false;
    }
    return true;
}

// Called at commit, after fallible preparation. Match the root to include
// vfork loans and file aliases. READY tasks may still have a rewound SVC.
void mm_changed(uintptr_t root, uintptr_t start, uintptr_t end, unsigned prot)
{
    if (start >= end || (prot & 2) || !cpu_exclusive()) // a sharer asked mm_unused before
        return;
    struct change c = {start, end, prot};
    struct task *me = this_cpu()->current;
    struct image *mm = me ? me->proc->mm : NULL;
    if (mm && mm->space.root == root && !disk_owner && me->proc->refs == 1 && mm->users == 1u + mm->busy)
        return; // nobody else can sleep in this space, busy is the caller's pin
    for (unsigned i = 0; i < task_end; i++) {
        struct task *t = processes[i];
        if (t && t == disk_owner && t->proc->mm->space.root == root) {
            // Finish the in-flight DMA before unwinding this stack.
            if (!t->bad_buffer && io_lost(t, c, t->saved->x))
                t->bad_buffer = true;
            continue;
        }
        if (!t || !t->saved || t->cpu || !t->sleeping || t->bad_buffer ||
            t->proc->mm->space.root != root || !buffer_lost(t, c))
            continue;
        t->bad_buffer = true;
        // The remaining-time pointer matters only on interruption.
        if (t->sleeping != DELAY) {
            cancel_wait(t);
            task_ready(t);
        }
    }
}

// Requests that wait see their arguments as they were at submission.
int stable_from_user(struct task *t, void *dst, uintptr_t src, size_t len)
{
    for (unsigned i = 0; t->stage && i < 4; i++) {
        const struct stage *s = &t->stage[i];
        if (s->data && src >= s->at && src - s->at <= s->len && len <= s->len - (src - s->at)) {
            memcpy(dst, (const char *)s->data + (src - s->at), len);
            return 0;
        }
    }
    return copy_from_user(&t->proc->mm->space, dst, src, len);
}

// A receive into provided buffers has its message header in the kernel.
int stable_to_user(struct task *t, uintptr_t dst, const void *src, size_t len)
{
    if (dst < USER_TOP || !t->stage || dst != t->stage[0].at || len > t->stage[0].len)
        return copy_to_user(&t->proc->mm->space, dst, src, len);
    memcpy(t->stage[0].data, src, len);
    return 0;
}
