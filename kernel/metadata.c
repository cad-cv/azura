// AArch64 stat/statx wire formats, ownership, timestamps and file controls.
// metadata_call resolves fd and *at variants before applying inode changes.
#include <kernel/sysno.h>
#include <kernel/anonfd.h>
#include <kernel/driver.h>
#include <kernel/disk.h>
#include <kernel/signal.h>
#include <kernel/unix.h>
#include <kernel/tty.h>
#include <kernel/notify.h>
#include <kernel/cgroup.h>
#include <kernel/fast.h>
#include <kernel/mount.h>
#include <kernel/xattr.h>
#include <arch/abi.h>

struct statx {
    unsigned mask, blksize;
    uint64_t attrs;
    unsigned links, uid, gid;
    uint16_t mode, pad;
    uint64_t ino, size, blocks, supported;
    long atime[2], btime[2], ctime[2], mtime[2];
    unsigned rmajor, rminor, major, minor;
    uint64_t spare[14];
};
_Static_assert(sizeof(struct statx) == 256, "stat ABI");

// Fills a struct stat or statx and returns its size.
size_t attributes_fill(struct task *t, struct dentry *d, bool extended, void *out)
{
    struct inode *n = d->node;
    unsigned links = n->links;
    if (!n->ext && TYPE(d) == DIR && links) {
        links++;
        for (struct dentry *c = __atomic_load_n(&d->children, __ATOMIC_ACQUIRE); c;
             c = __atomic_load_n(&c->next, __ATOMIC_ACQUIRE))
            if (TYPE(c) == DIR)
                links++;
    }
    size_t blocks = n->ext ? ext_sectors(n) : (n->size + 511) / 512;
    unsigned device = device_number(n);
    if (extended) {
        struct statx x = {.mask = 0x7ff,
                          .blksize = PAGE_SIZE,
                          .ino = n->ino,
                          .size = file_size(d),
                          .mode = n->mode,
                          .uid = uid_out(t, n->uid),
                          .gid = gid_out(t, n->gid),
                          .links = links,
                          .blocks = blocks,
                          .rmajor = DEVICE_MAJOR(device),
                          .rminor = DEVICE_MINOR(device),
                          .major = DEVICE_MAJOR(n->sb->dev),
                          .minor = DEVICE_MINOR(n->sb->dev)};
        memcpy(x.atime, n->times, 16);
        memcpy(x.mtime, n->times + 2, 16);
        memcpy(x.ctime, n->times + 4, 16);
        if (n->ext && ext_born(n, x.btime))
            x.mask |= 0x800;
        memcpy(out, &x, sizeof x);
        return sizeof x;
    }
    struct stat st = {.dev = n->sb->dev,
                      .ino = n->ino,
                      .size = file_size(d),
                      .mode = n->mode,
                      .uid = uid_out(t, n->uid),
                      .gid = gid_out(t, n->gid),
                      .links = links,
                      .rdev = device,
                      .blksize = PAGE_SIZE,
                      .blocks = blocks};
    memcpy(st.times, n->times, sizeof st.times);
    memcpy(out, &st, sizeof st);
    return sizeof st;
}

static int attributes(struct task *t, struct dentry *d, uintptr_t out, bool extended)
{
    char buf[sizeof(struct statx)];
    return copy_to_user(&t->proc->mm->space, out, buf, attributes_fill(t, d, extended, buf));
}

static int anonymous_stat(struct task *t, struct file *f, uint64_t *a)
{
    unsigned nr = a[8];
    struct superblock sb = {0};
    struct inode node = {.mode = (f->socket ? SOCK : f->pipe ? FIFO : 0) | 0600, .links = 1, .sb = &sb,
                         .ino = f->socket ? f->socket->ino : f->pipe ? pipe_id(f) : 1};
    struct dentry anon = {.node = &node};
    return attributes(t, &anon, a[nr == SYS_fstat ? 1 : nr == SYS_newfstatat ? 2 : 4], nr == SYS_statx);
}

static int set_times(struct task *t, struct dentry *d, uintptr_t addr, enum call_form form)
{
    struct inode *n = d->node;
    unsigned change = N_ACCESS | N_MODIFY;
    long times[4];
    uint64_t now = realtime_offset() + monotonic_ns();
    if (addr && copy_from_user(&t->proc->mm->space, times, addr, form == FORM_SECONDS ? 16 : sizeof times))
        return -EFAULT;
    if (addr && form == FORM_SECONDS) {
        times[2] = times[1];
        times[1] = times[3] = 0;
    } else if (addr && form == FORM_TIMEVAL)
        for (int i = 1; i < 4; i += 2) {
            if ((unsigned long)times[i] >= 1000000)
                return -EINVAL;
            times[i] *= 1000;
        }
    bool present = !addr || (times[1] == 1073741823 && times[3] == 1073741823);
    if (addr && times[1] == 1073741822 && times[3] == 1073741822)
        return 0;
    // Whoever may write may also touch. Any other time needs the owner.
    if (!fs_owned(t, n) && !(present && fs_access(t, n, 2)))
        return present ? -EACCES : -EPERM;
    for (int i = 0; i < 4; i += 2) {
        if (!addr || times[i + 1] == 1073741823) {
            times[i] = now / 1000000000;
            times[i + 1] = now % 1000000000;
        } else if (times[i + 1] == 1073741822) {
            memcpy(times + i, n->times + i, 16);
            change &= ~(i ? N_MODIFY : N_ACCESS);
        } else if ((unsigned long)times[i + 1] >= 1000000000)
            return -EINVAL;
    }
    memcpy(n->times, times, sizeof times);
    stamp(n, CHANGE);
    int err = ext_save(n);
    if (!err)
        notify(d, change == (N_ACCESS | N_MODIFY) ? N_ATTRIB : change);
    return err;
}

static int control(struct task *t, struct file *f, unsigned cmd, uintptr_t out)
{
    struct inode *n = f->entry->node;
    if (n->sb->kind == NSFS)
        return ns_ioctl(t, f->entry, cmd, out);
    if (cmd == 0x541b && TYPE(f->entry) == REG) {
        int bytes = n->size > (size_t)f->pos ? n->size - f->pos : 0;
        return copy_to_user(&t->proc->mm->space, out, &bytes, 4);
    }
    if (n->device == CDEV)
        return cdev_control(t, f, cmd, out);
    if (n->device == EVDEV)
        return input_ioctl(&t->proc->mm->space, f, cmd, out);
    if (n->device == VDA) {
        unsigned long size = n->size;
        int sector = 512;
        if (cmd == 0x80081272) // BLKGETSIZE64
            return copy_to_user(&t->proc->mm->space, out, &size, sizeof size);
        if (cmd == 0x1268) // BLKSSZGET
            return copy_to_user(&t->proc->mm->space, out, &sector, sizeof sector);
        return -ENOTTY;
    }
    if (n->device == RAMFB)
        return fb_ioctl(&t->proc->mm->space, cmd, out);
    if (!f->tty)
        return -ENOTTY;
    if (f->tty_generation != f->tty->generation)
        return -EIO;
    return tty_ioctl(t, f, cmd, out);
}

static int report(struct dentry *d, int err, unsigned mask)
{
    if (!err)
        notify(d, mask);
    return err;
}

static long call(struct task *t, uint64_t *a)
{
    static char path[PATHLEN];
    unsigned nr = a[8], flags = 0;
    struct dentry *d;
    struct mount *m = NULL;
    bool by_fd = nr == SYS_fstatfs || nr == SYS_fallocate || nr == SYS_ioctl || nr == SYS_ftruncate ||
                 nr == SYS_fchmod || nr == SYS_fchown || nr == SYS_fstat || (nr == SYS_utimensat && !a[1]);
    if (nr >= SYS_setxattr && nr <= SYS_fremovexattr) {
        // Set, get, list and remove, each by path, by link and by descriptor.
        unsigned kind = (nr - SYS_setxattr) / 3, by = (nr - SYS_setxattr) % 3;
        if (by == 2) {
            struct file *f = getfile(t, a[0]);
            if (!f || (f->flags & PATH_ONLY))
                return -EBADF;
            d = f->entry;
            m = f->mnt;
        } else {
            struct lookup r;
            int err = user_path(t, a[0], path);
            if (!err)
                err = lookup_path(t, CWD, path, !by, &r);
            if (err)
                return err;
            d = r.entry;
            m = r.mnt;
        }
        if (!d)
            return kind == 1 ? -ENODATA : kind == 2 ? 0 : -EOPNOTSUPP;
        if ((kind == 0 || kind == 3) && mnt_readonly(m))
            return -EROFS;
        long result = xattr_call(t, d, kind, a);
        if (!result && kind != 1 && kind != 2)
            notify(d, N_ATTRIB);
        return result;
    }
    if (nr == SYS_newfstatat || nr == SYS_utimensat || nr == SYS_faccessat2 || nr == SYS_fchmodat2)
        flags = a[3];
    if (nr == SYS_fchownat)
        flags = a[4];
    if (nr == SYS_statx)
        flags = a[2];
    if (flags & ~(0x100u | 0x1000u | (nr == SYS_faccessat2 ? 512u : 0u) |
                  (nr == SYS_statx  ? 0x6800u
                   : nr == SYS_newfstatat ? 0x800u
                              : 0u)))
        return -EINVAL;
    if (!by_fd) {
        int err = user_path(t, a[nr != SYS_truncate && nr != SYS_statfs], path);
        if (err)
            return err;
        if (!*path && (flags & 0x1000))
            by_fd = true;
        else {
            struct lookup r;
            err = lookup_path(t, (nr == SYS_statfs || nr == SYS_truncate) ? CWD : (int)a[0], path, !(flags & 256), &r);
            if (err)
                return err;
            d = r.entry;
            m = r.mnt;
        }
    }
    if (by_fd) {
        struct file *f = getfile(t, a[0]);
        if ((int)a[0] == CWD && (flags & 0x1000)) {
            d = t->proc->fs->cwd;
            m = t->proc->fs->cwdmnt;
        } else {
            if (f && f->socket && nr == SYS_ioctl)
                return unix_ioctl(t, f, a);
            if (f && f->pipe && nr == SYS_ioctl) {
                if (a[1] != 0x541b)
                    return -ENOTTY;
                int count = pipe_available(f);
                return copy_to_user(&t->proc->mm->space, a[2], &count, sizeof count);
            }
            if (f && f->ops && f->ops->ioctl && nr == SYS_ioctl)
                return f->ops->ioctl(t, f, a[1], a[2]);
            if (f && (f->ops || f->pidfd || f->uring) && nr == SYS_ioctl)
                return -ENOTTY;
            if (f && f->notify && nr == SYS_ioctl) {
                int count = notify_bytes(f);
                return a[1] == 0x541b ? copy_to_user(&t->proc->mm->space, a[2], &count, 4) : -ENOTTY;
            }
            if (f && !f->entry && (nr == SYS_fstat || nr == SYS_newfstatat || nr == SYS_statx))
                return anonymous_stat(t, f, a);
            // Pipes and sockets keep no owner or mode. runc hands them to the user.
            if (f && !f->entry && (nr == SYS_fchmod || nr == SYS_fchown))
                return nr == SYS_fchmod || own_capable(t, CAP_CHOWN) ||
                               (uid_in(t, a[1]) == t->fsuid && (unsigned)a[2] == UINT32_MAX)
                           ? 0
                           : -EPERM;
            if (!f || !f->entry)
                return -EBADF;
            if (nr != SYS_fstatfs && nr != SYS_fstat && !(flags & 0x1000) && (f->flags & PATH_ONLY))
                return -EBADF;
            if (nr == SYS_ioctl)
                return control(t, f, a[1], a[2]);
            if (nr == SYS_fallocate) {
                if (!(f->flags & 3)) return -EBADF;
                struct inode *n = f->entry->node;
                bool memory = n->sb->kind == TMPFS || n->sb->kind == SHMFS;
                if ((!n->ext && !memory) || TYPE(f->entry) != REG) return -EOPNOTSUPP;
                if (!(a[1] & 1) && (long)a[2] >= 0 && (long)a[3] > 0 &&
                    (a[2] > t->proc->fsize_limit || a[3] > t->proc->fsize_limit - a[2])) {
                    signal_send(t, (struct siginfo){.signo = 25, .code = 128});
                    return -EFBIG;
                }
                int err = fs_strip(t, n);
                if (err)
                    return err;
                return report(f->entry, (memory ? memory_fallocate : ext_fallocate)(n, a[1], a[2], a[3]), N_MODIFY);
            }
            if (nr == SYS_ftruncate && !(f->flags & 3))
                return -EINVAL;
            d = f->entry;
            m = f->mnt;
        }
    }
    struct inode *n = d->node;
    if (nr == SYS_statfs || nr == SYS_fstatfs) {
        struct superblock *sb = n->sb;
        unsigned long blocks = sb->kind != TMPFS ? 0 : sb->limit ? sb->limit : TMPFS_PAGES;
        unsigned long avail = blocks - sb->used;
        // Linux arm64 statfs, including the packed pair of fsid words.
        unsigned long st[15] = {sb->kind == PROCFS     ? 0x9fa0
                                : sb->kind == SYSFS    ? 0x62656572
                                : sb->kind == CGROUPFS ? 0x63677270
                                : sb->kind == NSFS     ? 0x6e736673
                                                       : 0x01021994,
                                PAGE_SIZE,
                                blocks,
                                avail,
                                avail,
                                0,
                                0,
                                sb->dev,
                                255,
                                PAGE_SIZE,
                                32};
        if (n->ext)
            ext_stats(st);
        if (m)
            st[10] |= (m->flags & 15) | (sb->readonly ? 1 : 0);
        return copy_to_user(&t->proc->mm->space, a[1], st, sizeof st);
    }
    if (!by_fd && !(flags & 256) && (nr == SYS_newfstatat || nr == SYS_statx) && TYPE(d) == LINK &&
        n->sb->kind == PROCFS) {
        struct file *f = proc_file(d);
        if (f && !f->entry)
            return anonymous_stat(t, f, a);
    }
    if (nr == SYS_fstat || nr == SYS_newfstatat || nr == SYS_statx)
        return attributes(t, d, a[nr == SYS_fstat ? 1 : nr == SYS_newfstatat ? 2 : 4], nr == SYS_statx);
    if (nr == SYS_faccessat || nr == SYS_faccessat2) {
        if (a[2] & ~7UL)
            return -EINVAL;
        if ((a[2] & 2) && ((n->ext && !ext_writable) || (synthetic(n) && (n->sb->kind == SYSFS || !(n->mode & 0222))) ||
                           (mnt_readonly(m) && (TYPE(d) == REG || TYPE(d) == DIR || TYPE(d) == LINK))))
            return -EROFS;
        if ((a[2] & 1) && TYPE(d) == REG && m && (m->flags & M_NOEXEC))
            return -EACCES;
        return fs_access(t, n, a[2]) ? 0 : -EACCES;
    }
    if (n->sb->kind == CGROUPFS && (nr == SYS_truncate || nr == SYS_ftruncate))
        return 0; // O_TRUNC in disguise
    if ((n->sb->kind != TMPFS && n->sb->kind != SHMFS && n->sb->kind != DEVFS && n->sb->kind != CGROUPFS &&
         !(n->ext && ext_writable)) ||
        mnt_readonly(m))
        return -EROFS;
    switch (nr) {
    case SYS_truncate:
        if (!fs_access(t, n, 2))
            return -EACCES;
        // Fall through.
    case SYS_ftruncate:
        if (TYPE(d) == DIR)
            return -EISDIR;
        if (TYPE(d) != REG || (long)a[1] < 0)
            return -EINVAL;
        if (a[1] > t->proc->fsize_limit) {
            signal_send(t, (struct siginfo){.signo = 25, .code = 128});
            return -EFBIG;
        }
        if (n->sb->kind == SHMFS && memfd_refuses(n, a[1], false))
            return -EPERM;
        if (region_text(n, false))
            return -ETXTBSY;
        {
            int err = fs_strip(t, n);
            if (err)
                return err;
        }
        return report(d, resize(n, a[1]), N_MODIFY);
    case SYS_fchmod:
    case SYS_fchmodat:
    case SYS_fchmodat2:
        return report(d, fs_chmod(t, d, a[nr == SYS_fchmod ? 1 : 2]), N_ATTRIB);
    case SYS_fchownat:
    case SYS_fchown:
    {
        unsigned uid = a[nr == SYS_fchownat ? 2 : 1], gid = a[nr == SYS_fchownat ? 3 : 2];
        if ((uid != UINT32_MAX && (uid = uid_in(t, uid)) == UINT32_MAX) ||
            (gid != UINT32_MAX && (gid = gid_in(t, gid)) == UINT32_MAX))
            return -EINVAL;
        return report(d, fs_chown(t, d, uid, gid), N_ATTRIB);
    }
    default:
        return set_times(t, d, a[2], call_form(a));
    }
}

// Only AT_EACCESS asks with the effective IDs, from the path lookup on.
long metadata_call(struct task *t, uint64_t *a)
{
    if (a[8] != SYS_faccessat && (a[8] != SYS_faccessat2 || (a[3] & 512)))
        return call(t, a);
    struct access_creds saved = cred_real(t);
    long result = call(t, a);
    cred_restore(t, saved);
    return result;
}
