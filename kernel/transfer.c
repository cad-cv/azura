// Scalar and vector transfers of open files other than streams: file_io,
// file_vector and file_vector2 (preadv2, pwritev2). Long ones on memory files
// go on after a page of the user buffer was missing.
#include <kernel/sysno.h>
#include <kernel/disk.h>
#include <kernel/driver.h>
#include <kernel/signal.h>
#include <kernel/unix.h>
#include <kernel/tty.h>
#include <kernel/boot.h>
#include <kernel/anonfd.h>
#include <kernel/nodefs.h>
#include <kernel/notify.h>
#include <kernel/pipe.h>
#include <kernel/smp.h>
#include <kernel/cgroup.h>

// Linux moves at most this much per call. It also bounds the lock hold.
#define MAX_TRANSFER 0x7ffff000UL

static long transfer_once(struct task *t, struct file *f, uintptr_t p, size_t len, bool write,
                          long *offset, bool partial)
{
    if ((f->flags & PATH_ONLY) || (f->flags & 3) == 3 || (f->flags & 3) == (write ? 0u : 1u))
        return -EBADF;
    if (len > INT64_MAX)
        return -EINVAL;
    if (TYPE(f->entry) == DIR)
        return -EISDIR;
    struct inode *n = f->entry->node;
    struct space *s = &t->proc->mm->space;
    if (len > MAX_TRANSFER)
        len = MAX_TRANSFER;
    size_t pos = write && (f->flags & APPEND) ? (long)n->size : *offset;
    if (!len)
        return 0;
    if (write && TYPE(f->entry) == REG && !synthetic(n)) {
        if (pos >= t->proc->fsize_limit) {
            signal_send(t, (struct siginfo){.signo = 25, .code = 128});
            return -EFBIG;
        }
        if (len > t->proc->fsize_limit - pos)
            len = t->proc->fsize_limit - pos;
    }
    int strip = write ? fs_strip(t, n) : 0;
    if (strip)
        return strip;
    bool file = n->ext && n->device == NORMAL;
    // O_DIRECT also goes through the cache, but writes reach the device.
    bool straight = (f->flags & DIRECT) && (file || n->device == VDA);
    if (straight && ((pos | len | p) & 511))
        return -EINVAL;
    if (file && write) {
        long done = ext_write(t, n, p, len, pos, offset, NULL);
        int err = straight && done > 0 ? disk_writeout(n, pos, done) : 0;
        return err ? err : done;
    }
    if (file || n->device == VDA) {
        long done = disk_io(t, n, p, len, write, offset, partial);
        int err = straight && write && done > 0 ? disk_writeout(n, pos, done) : 0;
        return err ? err : done;
    }
    if (n->sb->kind == NSFS)
        return -EINVAL;
    if (n->sb->kind == CGROUPFS && write)
        return cgroup_write(t, f->entry, p, len);
    if (n->sb->kind == CGROUPFS)
        return cgroup_read(t, n, p, len, offset);
    if (n->show)
        return write ? stream_write(t, f->entry, p, len) : stream_read(t, n, p, len, offset);
    if (n->sb->kind == PROCFS)
        return same(f->entry->name, "mem") ? proc_memory(t, f->entry, p, len, offset, write) :
               write ? proc_write(t, f->entry, p, len, offset) : proc_read(t, f->entry, p, len, offset);
    if (f->master)
        return pty_io(t, f, p, len, write, partial);
    if (f->tty) {
        int err = tty_access(t, f, write);
        if (err)
            return err < 0 ? err : 0;
        if (!write)
            return tty_read(t, f, p, len, partial);
        if (f->tty->slave)
            return pty_io(t, f, p, len, true, partial);
    }
    if (n->device == CDEV)
        return cdev_io(t, f, p, len, write, offset, partial);
    if (n->device == EVDEV)
        return write ? -EINVAL : input_read(t, f, p, len, partial);
    if (n->device == RAMFB) {
        if (pos >= FB_SIZE)
            return write ? -ENOSPC : 0;
        if (len > FB_SIZE - pos)
            len = FB_SIZE - pos;
        void *pixels = direct(fb_base + pos);
        int err = write ? copy_from_user(s, pixels, p, len) : copy_to_user(s, p, pixels, len);
        if (err)
            return err;
        if (write)
            gpu_fb_dirty();
        *offset = pos + len;
        return len;
    }
    if (n->device == KMSG)
        return log_io(s, p, len, offset, write);
    if (n->device == NUL)
        return write ? len : 0;
    if (write && n->device == FULL)
        return -ENOSPC;
    if (!write && n->device == RANDOM)
        return random_read(s, p, len, 0);
    if (write && n->sb->kind == SHMFS && memfd_refuses(n, pos + len, true))
        return -EPERM;
    if (!write && n->device == NORMAL) {
        if (pos >= n->size)
            return 0;
        if (len > n->size - pos)
            len = n->size - pos;
    }
    char buf[512];
    size_t done = 0;
    if (!write && (n->device == ZERO || n->device == FULL)) {
        while (done < len) {
            size_t count = PAGE_SIZE - (p + done) % PAGE_SIZE;
            if (count > len - done)
                count = len - done;
            int err = copy_to_user(s, p + done, zero_page, count);
            if (err)
                return done ? (long)done : err;
            done += count;
        }
        return done;
    }
    while (done < len) {
        size_t count = len - done;
        if (count > sizeof buf)
            count = sizeof buf;
        int err = 0;
        if (write) {
            err = copy_from_user(s, buf, p + done, count);
            if (!err && n->device == SERIAL) {
                for (size_t i = 0; i < count; i++)
                    tty_output(f->tty, buf[i]);
            } else if (!err && n->device == NORMAL) {
                if (pos + count > n->size)
                    err = resize(n, pos + count);
                if (!err)
                    err = inode_copy(n, pos, buf, count, true);
            }
        } else {
            if (n->device == NORMAL)
                inode_copy(n, pos, buf, count, false);
            else
                memset(buf, 0, count);
            err = copy_to_user(s, p + done, buf, count);
        }
        if (err)
            return done ? (long)done : err;
        if (!done && n->device == NORMAL)
            stamp(n, write ? MODIFY | CHANGE : ACCESS);
        done += count;
        pos += count;
        if (n->device == NORMAL)
            *offset = pos;
    }
    return done;
}

// Memory files and /dev/zero never sleep, but a long buffer may have a page
// that is still on the disk.
static bool resumes(struct file *f)
{
    struct inode *n = f->entry->node;
    return (n->device == NORMAL && !n->ext) || n->device == ZERO || n->device == FULL;
}

long file_io(struct task *t, struct file *f, uintptr_t p, size_t len, bool write,
             long *offset, bool partial)
{
    if (!resumes(f))
        return transfer_once(t, f, p, len, write, offset, partial);
    size_t done = partial ? 0 : t->progress;
    if (!partial)
        t->progress = 0;
    if (offset != &f->pos) // the position of the file has moved already
        *offset += done;
    long n = 0;
    while (done < len || !done) {
        n = transfer_once(t, f, p + done, len - done, write, offset, partial);
        done += n > 0 ? n : 0;
        if (!done || done >= len || !copy_cold())
            break;
        if (!partial && copy_later(t, done))
            return REPLAY;
        if (t == this_cpu()->current || fault_park(t, p + done, len - done, write ? 1 : 2))
            break;
    }
    return done ? (long)done : n;
}

long file_vector(struct task *t, struct file *f, uint64_t *a)
{
    if (a[2] > 1024)
        return -EINVAL;
    long total = 0, off = a[3];
    bool positional = a[8] == SYS_preadv || a[8] == SYS_pwritev;
    if (positional && off < 0)
        return -EINVAL;
    bool device = cdev_seekable(f->entry->node); // may sleep in any segment
    size_t skip = device || resumes(f) ? t->progress : 0;
    if (skip)
        t->progress = 0;
    for (unsigned i = 0; i < a[2]; i++) {
        struct {
            uintptr_t base, len;
        } v;
        if (stable_from_user(t, &v, a[1] + i * sizeof v, sizeof v))
            return total ? total : -EFAULT;
        if (v.len > INT64_MAX - (size_t)total)
            return total ? total : -EINVAL;
        if (skip) { // done before a page of the rest was missing
            size_t pass = skip < v.len ? skip : v.len;
            v.base += pass;
            v.len -= pass;
            skip -= pass;
            total += pass;
            if (positional)
                off += pass;
        }
        if (device && !v.len)
            continue;
        long n = file_io(t, f, v.base, v.len, a[8] == SYS_writev || a[8] == SYS_pwritev,
                         positional ? &off : &f->pos, total != 0 && !device);
        if (device && (t->state == WAITING || n == REPLAY)) {
            t->progress += total;
            return n;
        }
        if (device && n < 0 && total && copy_later(t, total))
            return REPLAY;
        if (total && resumes(f) && (n < 0 || (size_t)n < v.len) && copy_later(t, total + (n > 0 ? n : 0)))
            return REPLAY;
        if (n < 0)
            return total ? total : n;
        total += n;
        if ((size_t)n < v.len || t->bad_buffer ||
            (f->entry->node->ext && disk_interrupted(t)))
            break;
    }
    return total;
}

// preadv2 and pwritev2. Without FMODE_NOWAIT a file refuses RWF_NOWAIT.
long file_vector2(struct task *t, struct file *f, uint64_t *a)
{
    unsigned want = a[5], flags = f->flags;
    bool write = a[8] == SYS_pwritev2, stream = f->pipe || f->socket || f->counter || f->ops || f->notify;
    if ((want & ~0x3fu) || ((want & 0x30) && !write) || (want & 0x30) == 0x30 ||
        ((want & 8) && !stream))
        return -EOPNOTSUPP;
    uint64_t b[9] = {a[0], a[1], a[2], a[3], [8] = (a[3] == -1UL ? SYS_readv : SYS_preadv) + write};
    if (want & 8)
        f->flags |= NONBLOCK;
    if (want & 0x10)
        f->flags |= APPEND;
    if (want & 0x20)
        f->flags &= ~APPEND;
    long result = -EBADF;
    if (b[8] >= 69)
        result =
            stream ? -ESPIPE
            : !f->entry || (TYPE(f->entry) != REG && f->entry->node->device != VDA && !cdev_seekable(f->entry->node))
                ? -EINVAL
                : file_vector(t, f, b);
    else if (f->socket)
        result = unix_io(t, f, b);
    else if (f->counter)
        result = event_io(t, f, b);
    else if (f->ops)
        result = anon_io(t, f, b);
    else if (f->notify)
        result = notify_read(t, f, b);
    else if (f->pipe)
        result = pipe_io(t, f, b);
    else if (f->entry)
        result = file_vector(t, f, b);
    unsigned mode = NONBLOCK | APPEND;
    f->flags = (f->flags & ~mode) | (flags & mode);
    if (result > 0 && (want & 6) && f->entry && f->entry->node->ext) {
        int err = cache_sync(NULL); // park, a replay would write twice
        if (err)
            return err;
    }
    return result;
}
