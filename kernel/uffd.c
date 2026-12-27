// userfaultfd: faults of registered regions become messages, and ioctls fill
// the pages (COPY, ZEROPAGE) or lift the protection (WRITEPROTECT). A faulting
// task sleeps like for the disk and simply tries again once it is woken.
#include <kernel/uffd.h>
#include <kernel/smp.h>
#include <kernel/swap.h>

#define MASK (PAGE_SIZE - 1)
enum { F_WP = 1, F_SHMEM = 1 << 5, F_SIGBUS = 1 << 7, F_THREAD = 1 << 8, F_EXACT = 1 << 11 };
#define FEATURES (F_WP | F_SHMEM | F_SIGBUS | F_THREAD | F_EXACT)
enum { REGISTER = 0xc020aa00, UNREGISTER = 0x8010aa01, WAKE = 0x8010aa02, COPY = 0xc028aa03, ZEROPAGE = 0xc020aa04,
       WRITEPROTECT = 0xc018aa06, API = 0xc018aa3f };
enum { MSG_WRITE = 1, MSG_WP = 2 };
#define USER_ONLY 1
#define EVENT_PAGEFAULT 0x12

struct message { // 32 bytes, as in struct uffd_msg
    uint64_t event, flags, address, tid;
};
struct uffd {
    struct uffd *next;
    struct edges edges;
    uintptr_t root; // of the creator, 0 once that is gone
    uint64_t features;
    bool ready, user_only;
    struct wait_queue readers, faults;
    struct fault { unsigned tid, slot, flags; uintptr_t va; bool told; } *faults_of; // of threads that wait
    unsigned room;
};
static struct uffd *all;
bool uffd_used;

static bool waiting(struct uffd *u, unsigned i)
{
    struct fault *f = &u->faults_of[i];
    if (f->tid && (!processes[f->slot] || processes[f->slot]->tid != f->tid))
        f->tid = 0;
    return f->tid;
}

// The entry of a thread, or an unused one.
static struct fault *entry(struct uffd *u, struct task *t)
{
    struct fault *vacant = NULL;
    for (unsigned i = 0; i < u->room; i++)
        if (!waiting(u, i))
            vacant = vacant ? vacant : &u->faults_of[i];
        else if (u->faults_of[i].slot == t->slot)
            return &u->faults_of[i];
    if (vacant)
        return vacant;
    unsigned room = u->room ? 2 * u->room : 16;
    struct fault *more = kmalloc(room * sizeof *more);
    if (!more)
        return NULL;
    memset(more, 0, room * sizeof *more);
    if (u->room)
        memcpy(more, u->faults_of, u->room * sizeof *more);
    kfree(u->faults_of);
    vacant = &more[u->room];
    u->faults_of = more;
    u->room = room;
    return vacant;
}

static bool unread(struct uffd *u)
{
    for (unsigned i = 0; i < u->room; i++)
        if (waiting(u, i) && !u->faults_of[i].told)
            return true;
    return false;
}

static long uffd_read(struct task *t, struct file *f, void *buf, size_t len, struct wait_queue **q)
{
    (void)t;
    struct uffd *u = f->data;
    struct message *m = buf;
    size_t n = 0;
    if (!u->ready || len < sizeof *m)
        return -EINVAL;
    for (unsigned i = 0; i < u->room && (n + 1) * sizeof *m <= len; i++) {
        struct fault *w = &u->faults_of[i];
        if (!waiting(u, i) || w->told)
            continue;
        w->told = true;
        m[n++] = (struct message){EVENT_PAGEFAULT, w->flags, u->features & F_EXACT ? w->va : w->va & ~MASK,
                                  u->features & F_THREAD ? w->tid : 0};
    }
    *q = &u->readers;
    return n ? (long)(n * sizeof *m) : -EAGAIN;
}

static int uffd_events(struct task *t, struct file *f)
{
    (void)t;
    struct uffd *u = f->data;
    return !u->ready || !(f->flags & NONBLOCK) ? POLL_ERR : unread(u) ? POLL_IN : 0;
}

static void wake(struct uffd *u, uintptr_t lo, uintptr_t hi)
{
    bool any = false;
    for (unsigned i = 0; i < u->room; i++) {
        struct fault *w = &u->faults_of[i];
        if (w->tid && w->va >= lo && w->va < hi) {
            w->tid = 0;
            any = true;
        }
    }
    if (any)
        wake_all(&u->faults); // the others go back to sleep without a message
}

int uffd_fault(struct space *s, struct region *r, uintptr_t va, unsigned need, unsigned now, struct task *t)
{
    struct uffd *u = r->uffd;
    unsigned flags;
    if (now & 8) {
        if (!(need & 2) || !(r->flags & R_GUARD) || !user_guarded(s, va))
            return 0;
        flags = MSG_WRITE | MSG_WP;
    } else {
        // What a tmpfs file has already is only mapped.
        if ((now & 64) || !(r->flags & R_MISSING) || !need ||
            (r->file && chunk_present(r->file->node, r->offset + (va - r->start))))
            return 0;
        flags = need & 2 ? MSG_WRITE : 0;
    }
    if (u->features & F_SIGBUS)
        return FAULT_BUS;
    if (!t) // the copy fails and the call starts over with t
        return FAULT_BLOCKED;
    if (u->user_only && !t->trapped)
        return FAULT_BUS;
    struct fault *w = entry(u, t);
    if (!w)
        return FAULT_OOM;
    if (w->tid != t->tid || (w->va & ~MASK) != va || w->flags != flags) {
        *w = (struct fault){t->tid, t->slot, flags, t->trapped ? t->trapped : va, false};
        edge(&u->edges, POLL_IN);
        wake_all(&u->readers);
    }
    sleep_on(t, &u->faults, 0);
    return FAULT_BLOCKED;
}

static int fill(struct task *t, struct uffd *u, struct space *s, uintptr_t va, uintptr_t from, bool zero, bool guard)
{
    struct region *r = region_find(s->root, va);
    if (!r || !r->uffd)
        return -ENOENT;
    if (user_entry(s, va))
        return -EEXIST;
    struct inode *n = r->file ? r->file->node : NULL;
    size_t pos = r->offset + (va - r->start);
    bool shared = r->flags & R_SHARED;
    if (n && (pos >= n->size || (zero && shared)))
        return pos >= n->size ? -EFAULT : -EINVAL;
    if (n && shared && chunk_present(n, pos))
        return -EEXIST;
    uintptr_t pa = physical(zero_page);
    if (!zero) {
        if (!(pa = frame_alloc()))
            return -ENOMEM;
        if (copy_from_user(&t->proc->mm->space, direct(pa), from, PAGE_SIZE)) {
            free_pages(pa, 1);
            return -EFAULT;
        }
        if (shared) { // the file keeps its own frame
            char *p = chunk_fill(n, pos);
            if (p)
                page_copy(p, direct(pa));
            free_pages(pa, 1);
            if (!p)
                return -ENOMEM;
            pa = physical(p);
            page_get(pa);
        }
    }
    if (r->prot & 4)
        clean_code(pa);
    if (!user_map(s, va, pa, r->prot, shared ? OF_FILE | IS_SHARED : 0)) {
        if (!zero)
            free_pages(pa, 1);
        return -ENOMEM;
    }
    if (guard && (r->flags & R_GUARD))
        user_guard(s, va, va + PAGE_SIZE, true);
    (void)u;
    return 0;
}

static bool bad_range(uintptr_t at, size_t len)
{
    return ((at | len) & MASK) || !len || len > USER_TOP || at > USER_TOP - len;
}

// COPY and ZEROPAGE end with the bytes done or an error in the last field.
static long resolve_pages(struct task *t, struct uffd *u, struct space *s, unsigned cmd, uintptr_t arg)
{
    bool zero = cmd == ZEROPAGE;
    uint64_t a[5]; // dst, src, len, mode, copy or start, len, mode, zeropage
    unsigned words = zero ? 4 : 5;
    if (copy_from_user(&t->proc->mm->space, a, arg, words * 8))
        return -EFAULT;
    uintptr_t dst = a[0], src = zero ? 0 : a[1];
    size_t len = a[words - 3], done = 0;
    uint64_t flags = a[words - 2];
    if (bad_range(dst, len) || (flags & ~(zero ? 1UL : 3UL)) || (!zero && len > USER_TOP - src))
        return -EINVAL;
    if (!zero && user_ready(t, src, len, 1))
        return REPLAY;
    int err = 0;
    while (done < len && !(err = fill(t, u, s, dst + done, src + done, zero, flags & 2)))
        done += PAGE_SIZE;
    if (!done && (copy_cold() || err == -ENOMEM)) {
        if (err == -ENOMEM && memory_short(t) == FAULT_BLOCKED)
            return REPLAY;
        return err; // starts over with the source loaded
    }
    t->cold = 0;
    if (done && !(flags & 1))
        wake(u, dst, dst + done);
    long result = done ? (long)done : err;
    if (copy_to_user(&t->proc->mm->space, arg + (words - 1) * 8, &result, 8))
        return -EFAULT;
    return done == len ? 0 : done ? -EAGAIN : err;
}

static bool suitable(struct region *r, struct uffd *u)
{
    struct inode *n = r->file ? r->file->node : NULL;
    return !(r->flags & R_FIXED) && (!n || n->sb->kind == TMPFS || n->sb->kind == SHMFS) && (!r->uffd || r->uffd == u);
}

static long watch(struct uffd *u, struct space *s, uint64_t *a)
{
    uint64_t mode = a[2];
    if (bad_range(a[0], a[1]) || !mode || (mode & ~3UL))
        return -EINVAL;
    uintptr_t lo = a[0], hi = lo + a[1];
    if (!region_covers(s, lo, hi))
        return -EINVAL;
    for (uintptr_t va = lo; va < hi;) {
        struct region *r = region_find(s->root, va);
        if (!suitable(r, u))
            return r->uffd ? -EBUSY : -EINVAL;
        va = r->end;
    }
    int err = region_watch(s, lo, hi, u, u, (mode & 1 ? R_MISSING : 0) | (mode & 2 ? R_GUARD : 0));
    a[3] = 1 << 2 | 1 << 3 | 1 << 4 | (mode & 2 ? 1 << 6 : 0);
    return err;
}

static void unwatch(struct uffd *u, struct space *s, uintptr_t lo, uintptr_t hi)
{
    cpu_quiesce_range(s->root, lo, hi);
    for (uintptr_t va = lo; va < hi;) {
        struct region *r = region_after(s->root, va);
        if (!r || r->start >= hi)
            break;
        if (r->uffd == u && (r->flags & R_GUARD))
            user_guard(s, r->start > lo ? r->start : lo, r->end < hi ? r->end : hi, false);
        va = r->end;
    }
}

static long protect(struct uffd *u, struct space *s, uint64_t *a)
{
    if (bad_range(a[0], a[1]) || (a[2] & ~3UL) || (a[2] & 3) == 3)
        return -EINVAL;
    uintptr_t lo = a[0], hi = lo + a[1];
    for (uintptr_t va = lo; va < hi;) {
        struct region *r = region_find(s->root, va);
        if (!r || r->uffd != u || !(r->flags & R_GUARD))
            return -ENOENT;
        va = r->end;
    }
    cpu_quiesce_range(s->root, lo, hi);
    user_guard(s, lo, hi, a[2] & 1);
    if (!(a[2] & 3))
        wake(u, lo, hi);
    return 0;
}

static long uffd_ioctl(struct task *t, struct file *f, unsigned cmd, uintptr_t arg)
{
    struct uffd *u = f->data;
    struct space *own = &t->proc->mm->space, *s = space_live(u->root);
    uint64_t a[4] = {0};
    size_t size = cmd >> 16 & 0x3fff;
    if (cmd == API) {
        if (copy_from_user(own, a, arg, 24))
            return -EFAULT;
        bool bad = a[0] != 0xaa || (a[1] & ~(uint64_t)FEATURES) || u->ready;
        uint64_t features = a[1];
        a[1] = FEATURES;
        a[2] = 1UL << 63 | 3;
        if (bad)
            memset(a, 0, sizeof a);
        if (copy_to_user(own, arg, a, 24))
            return -EFAULT;
        if (bad)
            return -EINVAL;
        u->features = features;
        u->ready = true;
        return 0;
    }
    if (!u->ready)
        return -EINVAL;
    if (cmd != REGISTER && cmd != UNREGISTER && cmd != WAKE && cmd != COPY && cmd != ZEROPAGE && cmd != WRITEPROTECT)
        return -EINVAL;
    if (!s)
        return -ESRCH;
    if (cmd == COPY || cmd == ZEROPAGE)
        return resolve_pages(t, u, s, cmd, arg);
    if (copy_from_user(own, a, arg, size))
        return -EFAULT;
    if (cmd == WRITEPROTECT)
        return protect(u, s, a);
    if (cmd == REGISTER) {
        long err = watch(u, s, a);
        return err ? err : copy_to_user(own, arg, a, size) ? -EFAULT : 0;
    }
    if (bad_range(a[0], a[1]))
        return -EINVAL;
    if (cmd == UNREGISTER) {
        unwatch(u, s, a[0], a[0] + a[1]);
        int err = region_watch(s, a[0], a[0] + a[1], u, NULL, 0);
        if (err)
            return err;
    }
    wake(u, a[0], a[0] + a[1]);
    return 0;
}

static void uffd_release(struct file *f)
{
    struct uffd *u = f->data, **p = &all;
    struct space *s = space_live(u->root);
    if (s) {
        unwatch(u, s, 0, USER_TOP);
        region_watch(s, 0, USER_TOP, u, NULL, 0);
    }
    while (*p != u)
        p = &(*p)->next;
    *p = u->next;
    uffd_used = all;
    wake_all(&u->faults);
    wake_all(&u->readers);
    kfree(u->faults_of);
}

void uffd_gone(uintptr_t root)
{
    for (struct uffd *u = all; u; u = u->next)
        if (u->root == root)
            u->root = 0;
}

long uffd_create(struct task *t, unsigned flags)
{
    static const struct anon_ops ops = {"anon_inode:[userfaultfd]", uffd_read, uffd_events, uffd_release,
                                        .ioctl = uffd_ioctl};
    if (flags & ~(CLOEXEC | NONBLOCK | USER_ONLY))
        return -EINVAL;
    // vm.unprivileged_userfaultfd is 0, as by default on Linux.
    if (!(flags & USER_ONLY) && !capable(t, CAP_SYS_PTRACE))
        return -EPERM;
    struct uffd *u = kmalloc(sizeof *u);
    if (!u)
        return -ENOMEM;
    memset(u, 0, sizeof *u);
    u->root = t->proc->mm->space.root;
    u->user_only = flags & USER_ONLY;
    int fd = anon_install(t, &ops, u, flags & (CLOEXEC | NONBLOCK));
    if (fd < 0)
        return fd;
    u->next = all;
    all = u;
    uffd_used = true;
    getfile(t, fd)->edges = &u->edges;
    return fd;
}
