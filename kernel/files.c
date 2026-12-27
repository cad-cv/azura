// Descriptor tables and shared open descriptions. kernel/transfer.c has the
// scalar and vector transfers.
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
#include <kernel/cgroup.h>
#include <kernel/mount.h>

static int openat(struct task *t, uint64_t *a)
{
    static char path[PATHLEN];
    int err = user_path(t, a[1], path);
    if (err)
        return err;
    unsigned flags = a[2];
    bool create_new = flags & O_CREAT, exclusive = create_new && (flags & O_EXCL);
    bool dir = flags & O_DIRECTORY, only = flags & PATH_ONLY;
    if (only)
        create_new = exclusive = false;
    if (create_new && dir)
        return -EINVAL;
    struct lookup r;
    bool trailing = *path && path[length(path) - 1] == '/';
    err = resolve(t, a[0], path, trailing || (!(flags & O_NOFOLLOW) && !exclusive), &r);
    struct dentry *d = r.entry;
    if (r.anonymous) {
        if (dir)
            return -ENOTDIR;
        if (!r.anonymous->pipe || (flags & 3) != (r.anonymous->flags & 3))
            return -EACCES;
        return bind_fd(t, 0, r.anonymous, flags & CLOEXEC);
    }
    bool created = false;
    if (err == -ENOENT && create_new && r.parent) {
        if (r.trailing)
            return -EISDIR;
        if (!fs_access(t, r.parent->node, 2))
            return -EACCES;
        if (r.parent->node->sb->kind == CGROUPFS)
            return -EPERM;
        if (!writable(r.parent->node) || mnt_readonly(r.mnt))
            return -EROFS;
        d = create(r.parent, r.name, REG | fs_mode(t, r.parent->node, a[3] & 07777), NULL);
        if (!d)
            return -ENOMEM;
        if ((err = fs_owner(t, d))) {
            detach(d);
            release(d);
            return err;
        }
        created = true;
    } else if (err)
        return err;
    else if (exclusive)
        return -EEXIST;
    if (TYPE(d) == LINK && !only)
        return -ELOOP;
    if (dir && TYPE(d) != DIR)
        return -ENOTDIR;
    if (!only && TYPE(d) == SOCK)
        return -ENXIO;
    if (!only && TYPE(d) == DIR && (flags & (3 | O_TRUNC | O_CREAT)))
        return -EISDIR;
    // Exclusive access to a block device conflicts with its mount.
    if (!only && (flags & O_EXCL) && d->node->device == VDA && disk_mounted())
        return -EBUSY;
    // A device node without a driver.
    if (!only && (TYPE(d) == CHR || TYPE(d) == BLK) && d->node->device == NORMAL)
        return -ENXIO;
    if (!only &&
        ((TYPE(d) == REG && d->node->ext && !ext_writable) ||
         (synthetic(d->node) && !d->node->store && (d->node->sb->kind == SYSFS || !(d->node->mode & 0222))) ||
         (mnt_readonly(r.mnt) && (TYPE(d) == REG || TYPE(d) == DIR))) &&
        (flags & (3 | O_TRUNC)))
        return -EROFS;
    if (!only && r.mnt && (r.mnt->flags & M_NODEV) && (TYPE(d) == CHR || TYPE(d) == BLK))
        return -EACCES;
    if (!only && d->node->device == SERIAL && same(d->name, "tty") && !t->proc->ctty)
        return -ENXIO;
    if (d->node->device == RAMFB && !fb_base)
        return -ENODEV;
    unsigned mask = (flags & 3) == 1 ? 2 : (flags & 3) == 2 ? 6 : 4;
    if (!only && !created && !fs_access(t, d->node, mask | (flags & O_TRUNC ? 2 : 0)))
        return -EACCES;
    if ((flags & O_NOATIME) && !only && !fs_owned(t, d->node))
        return -EPERM;
    if (!only && proc_private(t, d))
        return -EACCES;
    if (!only && !created && (flags & (3 | O_TRUNC)) && region_text(d->node, false))
        return -ETXTBSY;
    int fd = install_at(t, r.mnt, d, flags);
    if (fd >= 0 && !only) {
        struct file *f = getfile(t, fd);
        if (d->node->device == EVDEV) {
            f->pos = input_head(f);
            f->edges = input_edges(f);
        }
        if (d->node->device == CDEV && (err = cdev_open(f))) {
            f->flags |= PATH_ONLY; // nothing to close
            close_fd(t, fd);
            return err;
        }
        if (d->node->device == PTMX || d->node->device == PTS ||
            (f->tty && same(d->name, "tty") && t->proc->ctty->slave)) {
            err = pty_open(t, f);
            if (err) {
                close_fd(t, fd);
                return err;
            }
        }
        if (f->tty && !f->master)
            tty_open(t, f);
    }
    if (fd >= 0 && created && d->parent->node->ext) {
        err = ext_create(d, NULL);
        if (err) {
            close_fd(t, fd);
            fd = err;
        }
    }
    if (fd < 0 && created) {
        detach(d);
        release(d);
        return fd;
    }
    if (fd >= 0 && !only && !created && (flags & O_TRUNC) && (err = fs_strip(t, d->node))) {
        close_fd(t, fd);
        return err;
    }
    if (fd >= 0 && !only && TYPE(d) == REG && (flags & O_TRUNC) &&
        (err = resize(d->node, 0))) {
        close_fd(t, fd);
        return err;
    }
    if (fd >= 0 && created)
        notify_entry(d, N_CREATE, 0);
    if (fd >= 0 && !only) {
        getfile(t, fd)->opened = true;
        notify(d, N_OPEN);
        if (TYPE(d) == REG && (flags & O_TRUNC) && !created)
            notify(d, N_MODIFY);
    }
    if (fd >= 0 && !only && TYPE(d) == FIFO)
        return fifo_open(t, fd);
    return fd;
}

static long entries(struct task *t, struct file *f, uintptr_t p, size_t size)
{
    struct dentry *dir = f->entry;
    if (!dir || TYPE(dir) != DIR)
        return -ENOTDIR;
    int err = ext_names(dir);
    if (err)
        return err;
    long used = 0, index = 0;
    struct dentry *child = dir->children;
    bool proc = dir->node->sb->kind == PROCFS;
    while (index < 2 || child || proc) {
        if (proc && index >= 2) {
            if (index < f->pos)
                index = f->pos;
            child = proc_next(dir, &index);
            if (!child)
                break;
        }
        struct dentry *d = index == 0 ? dir
                           : index == 1
                               ? (dir == t->proc->fs->root                               ? dir
                                  : dir->parent                                          ? dir->parent
                                  : f->mnt && f->mnt->covered && f->mnt->covered->parent ? f->mnt->covered->parent
                                                                                         : dir)
                               : child;
        const char *name = index == 0 ? "." : index == 1 ? ".." : d->name;
        if (!proc && index >= 2)
            index = child->cookie;
        if (index >= 2)
            child = child->next;
        if (index++ < f->pos)
            continue;
        struct {
            uint64_t ino, off;
            uint16_t reclen;
            uint8_t type;
            char name[256];
        } record = {d->node->ino, index, (19 + length(name) + 8) & ~7UL, TYPE(d) >> 12, {0}};
        memcpy(record.name, name, length(name) + 1);
        if (size < record.reclen)
            return used ? used : -EINVAL;
        if (copy_to_user(&t->proc->mm->space, p + used, &record, record.reclen))
            return used ? used : -EFAULT;
        used += record.reclen;
        size -= record.reclen;
        f->pos = index;
    }
    return used;
}

// Not before the call is over. Until then n is what it has so far, and t sits
// on a wait queue, where saving the access time could put it a second time.
static long moved(struct task *t, struct file *f, long n, bool write)
{
    if (t->state == WAITING)
        return n;
    if (n > 0)
        notify(f->entry, write ? N_MODIFY : N_ACCESS);
    if (n > 0 && !write)
        accessed(f->entry, f->flags);
    return n;
}

// The same for data that went from one descriptor to another.
static long passed(struct task *t, int in, int out, long n)
{
    struct file *f = getfile(t, in), *to = getfile(t, out);
    if (f)
        moved(t, f, n, false);
    if (to)
        moved(t, to, n, true);
    return n;
}

long files_call(struct task *t, uint64_t *a)
{
    if (a[8] == SYS_sync)
        return cache_sync(t);
    if (a[8] == SYS_openat)
        return openat(t, a);
    if (a[8] == SYS_pipe2)
        return pipe_create(t, a[0], a[1]);
    if (a[8] == SYS_close_range)
        return close_range(t, a[0], a[1], a[2]);
    if (a[8] >= SYS_vmsplice && a[8] <= SYS_tee)
        return passed(t, a[0], a[8] == SYS_splice ? (int)a[2] : -1, splice_call(t, a));
    if (a[8] == SYS_copy_file_range)
        return passed(t, a[0], a[2], copy_range(t, a));
    int fd = a[0];
    if (a[8] == SYS_dup3 && fd == (int)a[1] && call_form(a) == FORM_DUP2)
        return getfile(t, fd) ? fd : -EBADF;
    if (a[8] == SYS_dup3 && (fd == (int)a[1] || (a[2] & ~CLOEXEC)))
        return -EINVAL;
    struct file *f = getfile(t, fd);
    if (!f)
        return -EBADF;
    if (a[8] == SYS_flock || (a[8] == SYS_fcntl && a[1] >= 5 && a[1] <= 7))
        return lock_call(t, f, a);
    if (a[8] == SYS_dup)
        return bind_fd(t, 0, f, false);
    if (a[8] == SYS_dup3) {
        int target = a[1];
        if ((unsigned)target >= t->proc->fd_limit)
            return -EBADF;
        close_fd(t, target);
        return bind_fd(t, target, f, a[2] & CLOEXEC);
    }
    if (a[8] == SYS_close)
        return close_fd(t, fd);
    if (a[8] == SYS_fcntl) {
        uint64_t bit = 1UL << (fd % 64);
        uint64_t *flags = &t->proc->cloexec[fd / 64];
        switch (a[1]) {
        case 0:
        case 1030:
            if (a[2] >= t->proc->fd_limit)
                return -EINVAL;
            return bind_fd(t, a[2], f, a[1] == 1030);
        case 1:
            return !!(*flags & bit);
        case 2:
            *flags = (*flags & ~bit) | (a[2] & 1 ? bit : 0);
            return 0;
        case 1032:
            return f->pipe ? (long)f->pipe->capacity : -EBADF;
        case 1031:
            return f->pipe ? pipe_resize(f, a[2]) : -EBADF;
        case 1033: case 1034:
            return memfd_seals(f, a[1] == 1033, a[2]);
        case 3:
            return f->flags;
        case 4:
        {
            struct inode *n = f->entry ? f->entry->node : NULL;
            bool disk = n && ((n->ext && n->device == NORMAL) || n->device == VDA);
            unsigned change = 06000 | (f->pipe || disk ? DIRECT : 0);
            f->flags = (f->flags & ~change) | (a[2] & change);
            return 0;
        }
        default:
            return -EINVAL;
        }
    }
    if (f->flags & PATH_ONLY)
        return -EBADF;
    if (a[8] == SYS_sendfile)
        return moved(t, getfile(t, a[1]) ? getfile(t, a[1]) : f, moved(t, f, sendfile_call(t, f, a), true), false);
    if (a[8] == SYS_readahead)
        return readahead_call(t, f, a);
    if (a[8] >= SYS_preadv2)
        return moved(t, f, file_vector2(t, f, a), a[8] == SYS_pwritev2);
    if (a[8] == SYS_fadvise64) { // No readahead policy. Validate POSIX cache hints.
        if (f->pipe)
            return -ESPIPE;
        if (!f->entry || TYPE(f->entry) != REG || (long)a[2] < 0 || (unsigned)a[3] > 5)
            return -EINVAL;
        return 0;
    }
    if (a[8] == SYS_preadv || a[8] == SYS_pwritev) {
        if (f->pipe || f->socket)
            return -ESPIPE;
        if (!f->entry || (TYPE(f->entry) != REG && f->entry->node->device != VDA && !cdev_seekable(f->entry->node)))
            return -EINVAL;
        return moved(t, f, file_vector(t, f, a), a[8] == SYS_pwritev);
    }
    if (f->socket) {
        if (a[8] >= SYS_read && a[8] <= SYS_writev)
            return unix_io(t, f, a);
        return a[8] == SYS_getdents64                                             ? -ENOTDIR
               : a[8] == SYS_lseek || a[8] == SYS_pread64 || a[8] == SYS_pwrite64 ? -ESPIPE
                                                                                  : -EINVAL;
    }
    if (f->counter)
        return event_io(t, f, a);
    if (f->ops)
        return anon_io(t, f, a);
    if (f->notify)
        return notify_read(t, f, a);
    if (f->ep || f->pidfd || f->uring)
        return -EINVAL;
    if (f->pipe && a[8] >= SYS_read && a[8] <= SYS_writev)
        return moved(t, f, pipe_io(t, f, a), a[8] == SYS_write || a[8] == SYS_writev);
    long off = a[3];
    switch (a[8]) {
    case SYS_fsync:
    case SYS_fdatasync:
    case SYS_syncfs:
        if (f->entry && f->entry->node->device == CDEV)
            return cdev_of(f->entry->node)->sync ? cdev_of(f->entry->node)->sync(t, f) : -EINVAL;
        return f->entry && (f->entry->node->ext || f->entry->node->device == VDA) ? cache_sync(t) : 0;
    case SYS_getdents64:
        off = entries(t, f, a[1], a[2]);
        if (off >= 0) {
            notify(f->entry, N_ACCESS);
            accessed(f->entry, f->flags);
        }
        return off;
    case SYS_lseek: {
        if (f->pipe || (TYPE(f->entry) == CHR && f->entry->node->device != RAMFB && !cdev_seekable(f->entry->node)))
            return -ESPIPE;
        if (a[2] == 3 || a[2] == 4) { // SEEK_DATA and SEEK_HOLE
            struct inode *n = f->entry->node;
            size_t size = file_size(f->entry);
            if (TYPE(f->entry) == DIR)
                return -EINVAL;
            if (a[1] >= size)
                return -ENXIO;
            off = n->ext ? ext_seek(n, a[1], a[2] == 4) : a[2] == 4 ? size : a[1];
            return off < 0 ? off : (f->pos = off);
        }
        if (a[2] > 2)
            return -EINVAL;
        long base = a[2] == 2 ? (long)file_size(f->entry) : a[2] ? f->pos : 0;
        if (__builtin_add_overflow(base, (long)a[1], &off) || off < 0)
            return -EINVAL;
        return f->pos = off;
    }
    case SYS_readv:
    case SYS_writev:
        return moved(t, f, file_vector(t, f, a), a[8] == SYS_writev);
    case SYS_pread64:
    case SYS_pwrite64:
        if (off < 0)
            return -EINVAL;
        if (f->pipe || (TYPE(f->entry) == CHR && f->entry->node->device != RAMFB && !cdev_seekable(f->entry->node)))
            return -ESPIPE;
        return moved(t, f, file_io(t, f, a[1], a[2], a[8] == SYS_pwrite64, &off, false), a[8] == SYS_pwrite64);
    default:
        return moved(t, f, file_io(t, f, a[1], a[2], a[8] == SYS_write, &f->pos, false), a[8] == SYS_write);
    }
}
