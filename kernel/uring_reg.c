// io_uring_register: files, buffers, eventfd, probe and buffer rings, with
// uring_files for OP_FILES_UPDATE and what close has to drop.
#include <kernel/signal.h>
#include <kernel/uring.h>

#define MAX_FILES 32768u

void uring_drop_files(struct ring *r)
{
    struct file **files = r->files;
    unsigned n = r->nfiles;
    r->files = NULL;
    r->nfiles = 0;
    for (unsigned i = 0; i < n; i++)
        if (files[i])
            uring_put(files[i]);
    if (files)
        kfree(files);
}

void uring_drop_buffers(struct ring *r)
{
    if (r->buffers)
        kfree(r->buffers);
    r->buffers = NULL;
    r->nbuffers = 0;
}

static long set_files(struct task *t, struct ring *r, uintptr_t fds, unsigned off, unsigned n, bool fresh)
{
    if (!r->files)
        return -ENXIO;
    if (off > r->nfiles || n > r->nfiles - off)
        return -EINVAL;
    for (unsigned i = 0; i < n; i++) {
        int fd;
        if (uring_import(t, &fd, fds + 4UL * i, 4))
            return i ? (long)i : -EFAULT;
        if (fd == -2 && !fresh) // IORING_REGISTER_FILES_SKIP
            continue;
        struct file *f = fd == -1 ? NULL : getfile(t, fd), *old = r->files[off + i];
        if (fd != -1 && (!f || f->uring || (f->flags & PATH_ONLY)))
            return i ? (long)i : -EBADF;
        if (f)
            f->refs++;
        r->files[off + i] = f;
        if (old)
            uring_put(old);
    }
    return n;
}

long uring_files(struct task *t, struct ring *r, uintptr_t fds, unsigned off, unsigned n)
{
    return set_files(t, r, fds, off, n, false);
}

long uring_direct(struct request *q, int fd)
{
    struct ring *r = q->ring;
    unsigned want = q->sqe.opcode == OP_FILES_UPDATE ? ~0u : q->sqe.file_index, slot = want - 1;
    struct file *f = getfile(q->owner, fd);
    long err = !r->files ? ~want || q->sqe.opcode == OP_FILES_UPDATE ? -ENXIO : -ENFILE : f->uring ? -EBADF : 0;
    if (!~want) {
        for (slot = r->slot_from; slot < r->slot_to && slot < r->nfiles && r->files[slot]; slot++)
            ;
        if (!err && (slot >= r->slot_to || slot >= r->nfiles))
            err = -ENFILE;
    } else if (!err && slot >= r->nfiles)
        err = -EINVAL;
    if (!err) {
        struct file *old = r->files[slot];
        f->refs++;
        r->files[slot] = f;
        if (old)
            uring_put(old);
    }
    if (q->sqe.opcode != OP_FILES_UPDATE)
        close_fd(q->owner, fd);
    return err ? err : ~want ? 0 : (long)slot;
}

// OP_FILES_UPDATE with IORING_FILE_INDEX_ALLOC writes the slots back.
long uring_direct_all(struct request *q)
{
    struct task *t = q->owner;
    unsigned done = 0;
    long err = 0;
    for (; done < q->sqe.len; done++) {
        uintptr_t at = q->sqe.addr + 4UL * done;
        int fd, slot;
        if ((err = uring_import(t, &fd, at, 4)))
            break;
        struct file *f = getfile(t, fd);
        if ((err = !f || (f->flags & PATH_ONLY) ? -EBADF : uring_direct(q, fd)) < 0)
            break;
        slot = err;
        if (copy_to_user(&t->proc->mm->space, at, &slot, 4)) {
            uring_put(q->ring->files[slot]);
            q->ring->files[slot] = NULL;
            err = -EFAULT;
            break;
        }
    }
    return done ? (long)done : err;
}

static long add_files(struct task *t, struct ring *r, uintptr_t fds, unsigned n, bool sparse)
{
    if (r->files)
        return -EBUSY;
    if (!n)
        return -EINVAL;
    if (n > MAX_FILES || n > t->proc->fd_limit)
        return -EMFILE;
    r->files = kmalloc(n * sizeof *r->files);
    if (!r->files)
        return -ENOMEM;
    memset(r->files, 0, n * sizeof *r->files);
    r->nfiles = r->slot_to = n;
    r->slot_from = 0;
    for (unsigned i = 0; !sparse && i < n; i++) {
        long done = set_files(t, r, fds + 4UL * i, i, 1, true);
        if (done < 0) {
            uring_drop_files(r);
            return done;
        }
    }
    return 0;
}

// An empty entry is a hole.
static int check_buffers(struct task *t, const struct vector *v, unsigned n)
{
    for (; n--; v++) {
        if (!v->base && !v->len)
            continue;
        if (!v->base || !v->len || v->len > 1UL << 30 || v->base >= USER_TOP || v->len > USER_TOP - v->base ||
            !region_covers(&t->proc->mm->space, v->base, v->base + v->len))
            return -EFAULT;
    }
    return 0;
}

static long add_buffers(struct task *t, struct ring *r, uintptr_t p, unsigned n, bool sparse)
{
    if (r->buffers)
        return -EBUSY;
    if (r->shared && r->buffer_owner != t->proc)
        return -EFAULT;
    if (!n || n > 16384)
        return -EINVAL;
    r->buffers = kmalloc(n * sizeof *r->buffers);
    if (!r->buffers)
        return -ENOMEM;
    memset(r->buffers, 0, n * sizeof *r->buffers);
    int err = sparse ? 0 : uring_import(t, r->buffers, p, n * sizeof *r->buffers);
    if (!err)
        err = check_buffers(t, r->buffers, n);
    r->nbuffers = n;
    r->buffer_owner = t->proc;
    if (err)
        uring_drop_buffers(r);
    return err;
}

static long set_buffers(struct task *t, struct ring *r, uintptr_t p, unsigned off, unsigned n)
{
    if (!r->buffers)
        return -ENXIO;
    if (off > r->nbuffers || n > r->nbuffers - off)
        return -EINVAL;
    if (r->buffer_owner != t->proc)
        return -EFAULT;
    for (unsigned i = 0; i < n; i++) {
        struct vector v;
        int err = uring_import(t, &v, p + i * sizeof v, sizeof v);
        if (!err)
            err = check_buffers(t, &v, 1);
        if (err)
            return i ? (long)i : err;
        r->buffers[off + i] = v;
    }
    return n;
}

// The newer calls 13 to 16 for files and buffers. No tags.
static long resources(struct task *t, struct ring *r, unsigned op, uintptr_t p, unsigned size)
{
    struct { unsigned n, flags; uint64_t resv, data, tags; } reg;
    struct { unsigned off, resv; uint64_t data, tags; unsigned n, resv2; } up;
    _Static_assert(sizeof reg == 32 && sizeof up == 32, "io_uring_rsrc_register");
    if (size != 32)
        return -EINVAL;
    if (op == 13 || op == 15) {
        if (uring_import(t, &reg, p, sizeof reg))
            return -EFAULT;
        bool sparse = reg.flags & 1;
        if (!reg.n || reg.resv || (reg.flags & ~1u) || reg.tags || (sparse && reg.data))
            return -EINVAL;
        return op == 13 ? add_files(t, r, reg.data, reg.n, sparse) : add_buffers(t, r, reg.data, reg.n, sparse);
    }
    if (uring_import(t, &up, p, sizeof up))
        return -EFAULT;
    if (!up.n || up.resv || up.resv2 || up.tags)
        return -EINVAL;
    return op == 14 ? uring_files(t, r, up.data, up.off, up.n) : set_buffers(t, r, up.data, up.off, up.n);
}

static long probe(struct task *t, uintptr_t p, unsigned n)
{
    struct { uint8_t last, count; uint16_t resv; unsigned resv2[3];
             struct { uint8_t op, resv; uint16_t flags; unsigned resv2; } ops[OP_LAST]; } out;
    struct space *s = &t->proc->mm->space;
    if (n > 256)
        return -EINVAL;
    if (n > OP_LAST)
        n = OP_LAST;
    size_t len = 16 + n * sizeof out.ops[0];
    if (copy_from_user(s, &out, p, len))
        return -EFAULT;
    for (size_t i = 0; i < len; i++)
        if (((char *)&out)[i])
            return -EINVAL;
    out.last = OP_LAST - 1;
    out.count = n;
    for (unsigned i = 0; i < n; i++) {
        out.ops[i].op = i;
        out.ops[i].flags = uring_supported(i);
    }
    return copy_to_user(s, p, &out, len);
}

long uring_register(struct task *t, uint64_t *a)
{
    struct file *f = getfile(t, a[0]);
    if (!f)
        return -EBADF;
    if (!f->uring)
        return -EOPNOTSUPP;
    struct ring *r = f->uring;
    unsigned op = a[1], n = a[3];
    if (r->submitter && r->submitter != t)
        return -EEXIST;
    bool empty = !a[2] && !n;
    switch (op) {
    case 0: return add_buffers(t, r, a[2], n, false);
    case 1:
        if (!empty) return -EINVAL;
        if (!r->buffers) return -ENXIO;
        uring_drop_buffers(r);
        return 0;
    case 2: return add_files(t, r, a[2], n, false);
    case 3:
        if (!empty) return -EINVAL;
        if (!r->files) return -ENXIO;
        uring_drop_files(r);
        return 0;
    case 4: case 7: { // EVENTFD, EVENTFD_ASYNC
        int fd;
        if (n != 1) return -EINVAL;
        if (r->eventfd) return -EBUSY;
        if (copy_from_user(&t->proc->mm->space, &fd, a[2], 4)) return -EFAULT;
        struct file *e = getfile(t, fd);
        if (!e) return -EBADF;
        if (!e->counter) return -EINVAL;
        e->refs++;
        r->eventfd = e;
        r->event_async = op == 7;
        return 0;
    }
    case 5:
        if (!empty) return -EINVAL;
        if (!r->eventfd) return -ENXIO;
        uring_put(r->eventfd);
        r->eventfd = NULL;
        return 0;
    case 6: { // FILES_UPDATE
        struct { unsigned offset, resv; uint64_t fds; } up;
        if (copy_from_user(&t->proc->mm->space, &up, a[2], sizeof up)) return -EFAULT;
        return up.resv || !n ? -EINVAL : uring_files(t, r, up.fds, up.offset, n);
    }
    case 8: return probe(t, a[2], n);
    case 12: // ENABLE_RINGS
        if (!empty) return -EINVAL;
        if (!(r->flags & SETUP_DISABLED)) return -EBADFD;
        r->flags &= ~SETUP_DISABLED;
        if (r->flags & SETUP_SINGLE)
            r->submitter = t;
        if (r->flags & SETUP_SQPOLL)
            uring_sq_wake(r);
        return 0;
    case 13 ... 16: return resources(t, r, op, a[2], n);
    case 25: { // FILE_ALLOC_RANGE
        struct { unsigned off, len; uint64_t resv; } range;
        if (uring_import(t, &range, a[2], sizeof range)) return -EFAULT;
        if (range.len > UINT32_MAX - range.off) return -EOVERFLOW;
        if (n || range.resv || range.off > r->nfiles || range.len > r->nfiles - range.off) return -EINVAL;
        r->slot_from = range.off;
        r->slot_to = range.off + range.len;
        return 0;
    }
    case 22: case 23: case 26: return uring_groups(t, r, op, a[2], n);
    default: return -EINVAL;
    }
}

