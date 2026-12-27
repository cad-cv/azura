// splice, tee, vmsplice, sendfile and copy_file_range through one kernel
// staging buffer. The disk mutex guards the staging buffer. A pipe is marked
// busy while its peer may park, so nobody else consumes or fills it in between.
#include <kernel/sysno.h>
#include <kernel/disk.h>
#include <kernel/pipe.h>
#include <kernel/signal.h>
#include <kernel/unix.h>

#define NO_WAIT 2 // SPLICE_F_NONBLOCK
#define MAX_TRANSFER 0x7ffff000UL
static char stage[65536];

static bool readable(struct file *f)
{
    return f && !(f->flags & (PATH_ONLY | 1));
}

static bool writes(struct file *f)
{
    unsigned mode = f ? f->flags & 3 : 0;
    return f && !(f->flags & PATH_ONLY) && (mode == 1 || mode == 2);
}

static bool regular(struct file *f)
{
    return f->entry && TYPE(f->entry) == REG && !synthetic(f->entry->node);
}

// Every blocking case waits here for either end and replays the call. Nothing
// has moved yet, so a restart is harmless.
static long wait(struct task *t, struct file *in, struct file *out)
{
    sleep_on_files(t, in, out);
    return 0;
}

static long pull(struct task *t, struct file *f, long *pos, size_t n)
{
    if (f->socket)
        return unix_kernel_io(t, f, stage, n, false);
    if (f->entry->node->device == ZERO) {
        memset(stage, 0, n);
        return n;
    }
    size_t size = f->entry->node->size;
    if ((size_t)*pos >= size)
        return 0;
    if (n > size - *pos)
        n = size - *pos;
    int err = inode_copy(f->entry->node, *pos, stage, n, false);
    if (err)
        return err;
    *pos += n;
    return n;
}

static long push(struct task *t, struct file *f, long *pos, size_t n)
{
    if (f->socket)
        return unix_kernel_io(t, f, stage, n, true);
    struct inode *node = f->entry->node;
    if (node->device == NUL)
        return n;
    if ((uint64_t)*pos >= t->proc->fsize_limit) {
        signal_send(t, (struct siginfo){.signo = 25, .code = 128});
        return -EFBIG;
    }
    if (n > t->proc->fsize_limit - (uint64_t)*pos)
        n = t->proc->fsize_limit - (uint64_t)*pos;
    int err = fs_strip(t, node);
    if (err)
        return err;
    if (node->ext)
        return ext_write(t, node, 0, n, *pos, pos, (unsigned char *)stage);
    if (node->sb->kind != TMPFS && node->sb->kind != SHMFS)
        return -EROFS;
    if (node->sb->kind == SHMFS && memfd_refuses(node, *pos + n, true))
        return -EPERM;
    size_t end = *pos + n;
    err = end > node->size ? resize(node, end) : 0;
    if (err)
        return err;
    if ((err = inode_copy(node, *pos, stage, n, true)))
        return err;
    stamp(node, MODIFY | CHANGE);
    *pos = end;
    return n;
}

static long broken(struct task *t)
{
    signal_direct(t, (struct siginfo){.signo = 13, .pid = t->proc->pid});
    return -EPIPE;
}

static long fill(struct task *t, struct file *in, long *pos, struct file *out, size_t len, unsigned flags)
{
    struct channel *c = out->pipe;
    size_t done = 0;
    while (done < len) {
        if (!c->readers)
            return done ? (long)done : broken(t);
        size_t n = pipe_room(out);
        if (c->busy || !n) {
            if (done)
                break;
            return !c->busy && ((flags & NO_WAIT) || (out->flags & NONBLOCK)) ? -EAGAIN : wait(t, in, out);
        }
        if ((out->flags & DIRECT) && n > PAGE_SIZE)
            n = PAGE_SIZE;
        if (n > len - done)
            n = len - done;
        if (n > sizeof stage)
            n = sizeof stage;
        c->busy = true;
        long got = pull(t, in, pos, n);
        c->busy = false;
        if (got > 0)
            pipe_put(out, stage, got);
        pipe_changed(c);
        if (got <= 0) {
            if (done || got != -EAGAIN || (flags & NO_WAIT) || (in->flags & NONBLOCK))
                return done ? (long)done : got;
            return wait(t, in, out);
        }
        done += got;
        if (disk_interrupted(t))
            break;
    }
    return done;
}

static long drain(struct task *t, struct file *in, struct file *out, long *pos, size_t len, unsigned flags)
{
    struct channel *c = in->pipe;
    size_t done = 0;
    while (done < len) {
        if (c->busy || !c->used) {
            if (done || (!c->busy && !c->writers))
                break;
            return !c->busy && ((flags & NO_WAIT) || (in->flags & NONBLOCK)) ? -EAGAIN : wait(t, in, out);
        }
        size_t n = c->used < sizeof stage ? c->used : sizeof stage;
        if (n > len - done)
            n = len - done;
        pipe_peek(c, 0, stage, n);
        c->busy = true;
        long put = push(t, out, pos, n);
        c->busy = false;
        if (put > 0)
            pipe_drop(c, put);
        pipe_changed(c);
        if (put <= 0) {
            if (done || put != -EAGAIN || (out->flags & NONBLOCK))
                return done ? (long)done : put;
            return wait(t, in, out);
        }
        done += put;
        if (disk_interrupted(t))
            break;
    }
    return done;
}

// Between pipes nothing parks. tee copies and leaves the source intact.
static long join(struct task *t, struct file *in, struct file *out, size_t len, unsigned flags, bool keep)
{
    struct channel *a = in->pipe, *b = out->pipe;
    if (a == b)
        return -EINVAL;
    size_t done = 0;
    while (done < len) {
        size_t have = a->used - (keep ? done : 0), room = pipe_room(out);
        if (!b->readers)
            return done ? (long)done : broken(t);
        if (a->busy || b->busy || !have || !room) {
            if (done || (!have && !a->busy && !a->writers))
                break;
            bool now = (flags & NO_WAIT) || ((in->flags | out->flags) & NONBLOCK);
            return now && !a->busy && !b->busy ? -EAGAIN : wait(t, in, out);
        }
        size_t n = len - done;
        n = n < have ? n : have;
        n = n < room ? n : room;
        if (n > PAGE_SIZE)
            n = PAGE_SIZE;
        pipe_peek(a, keep ? done : 0, stage, n);
        pipe_put(out, stage, n);
        if (!keep)
            pipe_drop(a, n);
        done += n;
    }
    pipe_changed(a);
    pipe_changed(b);
    return done;
}

static int offset_in(struct task *t, uintptr_t p, struct file *f, long *pos)
{
    *pos = f->pos;
    if (p && copy_from_user(&t->proc->mm->space, pos, p, sizeof *pos))
        return -EFAULT;
    return *pos < 0 ? -EINVAL : 0;
}

static long offset_out(struct task *t, uintptr_t p, struct file *f, long pos, long result)
{
    if (result <= 0 || t->state == WAITING)
        return result;
    if (!p)
        f->pos = pos;
    else if (fault_park(t, p, sizeof pos, 2) || copy_to_user(&t->proc->mm->space, p, &pos, sizeof pos))
        return -EFAULT;
    return result;
}

static long splice(struct task *t, uint64_t *a)
{
    size_t len = a[4];
    unsigned flags = a[5];
    if (!len)
        return 0;
    if (flags & ~15u)
        return -EINVAL;
    struct file *in = getfile(t, a[0]), *out = getfile(t, a[2]);
    if (!readable(in) || !writes(out))
        return -EBADF;
    if (len > MAX_TRANSFER)
        len = MAX_TRANSFER;
    if ((in->pipe && a[1]) || (out->pipe && a[3]))
        return -ESPIPE;
    if (in->pipe && out->pipe)
        return join(t, in, out, len, flags, false);
    long pos, result;
    int err;
    if (in->pipe) {
        bool plain = regular(out);
        if (!plain && !out->socket && (!out->entry || out->entry->node->device != NUL))
            return -EINVAL;
        if (out->socket && a[3])
            return -ESPIPE;
        if (out->flags & APPEND)
            return -EINVAL;
        if ((err = offset_in(t, a[3], out, &pos)))
            return err;
        result = drain(t, in, out, &pos, len, flags);
        return plain ? offset_out(t, a[3], out, pos, result) : result;
    }
    if (!out->pipe)
        return -EINVAL;
    if (in->socket ? a[1] != 0 : !in->entry || (!regular(in) && in->entry->node->device != ZERO))
        return in->socket ? -ESPIPE : -EINVAL;
    if ((err = offset_in(t, a[1], in, &pos)))
        return err;
    result = fill(t, in, &pos, out, len, flags);
    return in->socket ? result : offset_out(t, a[1], in, pos, result);
}

long splice_call(struct task *t, uint64_t *a)
{
    if (a[8] == SYS_splice)
        return splice(t, a);
    if (a[8] == SYS_tee) {
        if (a[3] & ~15UL)
            return -EINVAL;
        if (!a[2])
            return 0;
        struct file *in = getfile(t, a[0]), *out = getfile(t, a[1]);
        if (!readable(in) || !writes(out))
            return -EBADF;
        if (!in->pipe || !out->pipe)
            return -EINVAL;
        return join(t, in, out, a[2] > MAX_TRANSFER ? MAX_TRANSFER : a[2], a[3], true);
    }
    // vmsplice copies. SPLICE_F_GIFT is a hint and changes nothing.
    struct file *f = getfile(t, a[0]);
    if (a[3] & ~15UL)
        return -EINVAL;
    if (!f || (f->flags & PATH_ONLY) || !f->pipe)
        return -EBADF;
    uint64_t io[9] = {a[0], a[1], a[2], [8] = f->flags & 3 ? SYS_writev : SYS_readv};
    unsigned flags = f->flags;
    if (a[3] & NO_WAIT)
        f->flags |= NONBLOCK;
    long result = pipe_io(t, f, io);
    f->flags = flags;
    return result;
}

// Move file data without a pipe, in stages of up to 64 KiB.
static long move(struct task *t, struct file *in, long *from, struct file *out, long *to, size_t len)
{
    size_t done = 0;
    while (done < len) {
        size_t n = len - done < sizeof stage ? len - done : sizeof stage;
        if (out->pipe) {
            size_t room = out->pipe->busy ? 0 : pipe_room(out);
            if (!out->pipe->readers)
                return done ? (long)done : broken(t);
            if (!room) {
                if (done)
                    break;
                return (out->flags & NONBLOCK) && !out->pipe->busy ? -EAGAIN : wait(t, in, out);
            }
            n = n < room ? n : room;
            if ((out->flags & DIRECT) && n > PAGE_SIZE)
                n = PAGE_SIZE;
            out->pipe->busy = true;
        }
        long start = *from, got = pull(t, in, from, n), put = got;
        if (out->pipe) {
            out->pipe->busy = false;
            if (got > 0)
                pipe_put(out, stage, got);
            pipe_changed(out->pipe);
        } else if (got > 0)
            put = push(t, out, to, got);
        if (put <= 0) {
            *from = start;
            if (!done && put == -EAGAIN && !(out->flags & NONBLOCK))
                return wait(t, in, out);
            return done ? (long)done : put;
        }
        *from = start + put;
        done += put;
        if (put < got || t->bad_buffer || disk_interrupted(t))
            break;
    }
    return done;
}

long sendfile_call(struct task *t, struct file *out, uint64_t *a)
{
    struct file *in = getfile(t, a[1]);
    if (!readable(in) || !writes(out))
        return -EBADF;
    if (out->flags & APPEND)
        return -EINVAL;
    if (!in->entry || !regular(in))
        return a[2] && in->pipe ? -ESPIPE : -EINVAL;
    if (!out->pipe && !out->socket && (!out->entry || (!regular(out) && out->entry->node->device != NUL)))
        return -EINVAL;
    long pos, to = out->pos;
    int err = offset_in(t, a[2], in, &pos);
    if (err)
        return err;
    long result = move(t, in, &pos, out, &to, a[3] > MAX_TRANSFER ? MAX_TRANSFER : a[3]);
    if (result > 0 && out->entry && regular(out))
        out->pos = to;
    return offset_out(t, a[2], in, pos, result);
}

long copy_range(struct task *t, uint64_t *a)
{
    struct file *in = getfile(t, a[0]), *out = getfile(t, a[2]);
    size_t len = a[4];
    if (!in || !out)
        return -EBADF;
    if (a[5])
        return -EINVAL;
    if ((in->entry && TYPE(in->entry) == DIR) || (out->entry && TYPE(out->entry) == DIR))
        return -EISDIR;
    if (!in->entry || !out->entry || TYPE(in->entry) != REG || TYPE(out->entry) != REG)
        return -EINVAL;
    if (!readable(in) || !writes(out) || (out->flags & APPEND))
        return -EBADF;
    struct inode *src = in->entry->node, *dst = out->entry->node;
    if (src->sb != dst->sb)
        return -EXDEV;
    if (!regular(in))
        return -EINVAL;
    long from, to;
    int err = offset_in(t, a[1], in, &from);
    if (!err)
        err = offset_in(t, a[3], out, &to);
    if (err)
        return err;
    if (len > INT64_MAX - (size_t)from || len > INT64_MAX - (size_t)to)
        return -EOVERFLOW;
    if ((size_t)from >= src->size)
        return 0;
    if (len > src->size - from)
        len = src->size - from;
    if (len > MAX_TRANSFER)
        len = MAX_TRANSFER;
    if (src == dst && from < to + (long)len && to < from + (long)len)
        return -EINVAL;
    if (!len)
        return 0;
    long result = move(t, in, &from, out, &to, len);
    result = offset_out(t, a[1], in, from, result);
    return offset_out(t, a[3], out, to, result);
}

// Pull file blocks through the cache so that later reads hit it.
long readahead_call(struct task *t, struct file *f, uint64_t *a)
{
    if (!readable(f))
        return -EBADF;
    if (!f->entry || TYPE(f->entry) != REG)
        return -EINVAL;
    struct inode *n = f->entry->node;
    size_t len = a[2];
    if (!n->ext || (long)a[1] < 0)
        return (long)a[1] < 0 ? -EINVAL : 0;
    if (len > 2UL << 20) // as much as Linux reads ahead by force
        len = 2UL << 20;
    for (size_t pos = a[1] & ~(PAGE_SIZE - 1); pos < a[1] + len && pos < n->size; pos += PAGE_SIZE) {
        char byte;
        if (disk_interrupted(t) || inode_copy(n, pos, &byte, 1, false))
            break;
    }
    return 0;
}
