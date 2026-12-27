// Namespace syscalls. Validate both ends of link and rename before
// changing any lists. An open file can outlive its last directory entry.
#include <kernel/sysno.h>
#include <kernel/swap.h>
#include <kernel/disk.h>
#include <kernel/vfs.h>
#include <kernel/cgroup.h>
#include <kernel/mount.h>
#include <kernel/notify.h>

// A name that something is mounted on stays, unless only other namespaces
// see that mount. They lose it.
static int mutable(struct task *t, struct mount *m, struct dentry *d)
{
    if (mounted(d) || (m && m->root == d))
        return -EBUSY;
    if (!writable(d->node) || mnt_readonly(m))
        return -EROFS;
    if (d->node->device == PTS) // belongs to its terminal
        return -EPERM;
    while (d->mounts) {
        struct mount *over = NULL;
        each_mount(p)
            if (p->covered == d) {
                if (&p->ns->ns == t->ns->of[NS_MNT])
                    return -EBUSY;
                over = p;
            }
        mount_detach(over);
    }
    return 0;
}

static int remove_entry(struct task *t, struct lookup *r, unsigned flags)
{
    struct dentry *d = r->entry;
    if (flags & ~512u)
        return -EINVAL;
    if (same(r->name, "."))
        return -EINVAL;
    if (same(r->name, ".."))
        return -ENOTEMPTY;
    if (d->node->sb->kind == CGROUPFS)
        return flags ? cgroup_rmdir(d) : -EPERM;
    int err = mutable(t, r->mnt, d);
    if (err)
        return err;
    if (TYPE(d) == DIR && !flags)
        return -EISDIR;
    if (TYPE(d) != DIR && flags)
        return -ENOTDIR;
    if ((err = ext_names(d)))
        return err;
    if (d->children)
        return -ENOTEMPTY;
    if (d->node->ext && (err = ext_remove(d)))
        return err;
    detach(d);
    if (TYPE(d) != DIR)
        notify_inode(d->node, N_ATTRIB);
    notify_entry(d, N_DELETE, 0);
    release(d);
    return 0;
}

// Two names trade places. Directories may be full and of either kind.
static int exchange(struct dentry *a, struct dentry *b)
{
    static char name[256];
    struct dentry *home = a->parent, *other = b->parent;
    for (struct dentry *p = home; p; p = p->parent)
        if (p == b)
            return -EINVAL;
    int err = a->node->ext ? ext_swap(a, b) : 0;
    if (err)
        return err;
    unsigned cookie = notify_cookie(), second = notify_cookie();
    notify_entry(a, N_MOVED_FROM, cookie);
    notify_entry(b, N_MOVED_FROM, second);
    retain(home);
    retain(other);
    memcpy(name, a->name, sizeof name);
    detach(a);
    detach(b);
    attach(a, other, b->name);
    attach(b, home, name);
    release(home);
    release(other);
    notify_entry(a, N_MOVED_TO, cookie);
    notify_entry(b, N_MOVED_TO, second);
    notify_inode(a->node, N_MOVE_SELF);
    notify_inode(b->node, N_MOVE_SELF);
    return 0;
}

static int move(struct task *t, struct lookup *src, struct lookup *dst, unsigned flags)
{
    struct dentry *from = src->entry, *to = dst->entry;
    bool swap = flags & 2; // RENAME_EXCHANGE
    if (flags > 2)
        return -EINVAL;
    if (same(src->name, ".") || same(src->name, "..") || same(dst->name, ".") ||
        same(dst->name, ".."))
        return -EBUSY;
    int err = mutable(t, src->mnt, from);
    if (err)
        return err;
    if (to && (err = mutable(t, dst->mnt, to)))
        return err;
    struct dentry *parent = to ? to->parent : dst->parent;
    if (parent->node->sb != from->node->sb || src->mnt != dst->mnt)
        return -EXDEV;
    if (to && flags == 1)
        return -EEXIST;
    if (!to && swap)
        return -ENOENT;
    if (to && to->node == from->node)
        return 0;
    if (dst->trailing && TYPE(from) != DIR)
        return -ENOTDIR;
    for (struct dentry *p = parent; p; p = p->parent)
        if (p == from)
            return -EINVAL;
    if (swap)
        return exchange(from, to);
    if (to) {
        if (TYPE(to) == DIR && TYPE(from) != DIR)
            return -EISDIR;
        if (TYPE(to) != DIR && TYPE(from) == DIR)
            return -ENOTDIR;
        if ((err = ext_names(to)))
            return err;
        if (to->children)
            return -ENOTEMPTY;
    }
    if (from->node->ext && (err = ext_rename(from, to, parent, dst->name)))
        return err;
    unsigned cookie = notify_cookie();
    notify_entry(from, N_MOVED_FROM, cookie);
    if (to)
        detach(to);
    detach(from);
    attach(from, parent, dst->name);
    notify_entry(from, N_MOVED_TO, cookie);
    if (to)
        notify_inode(to->node, N_ATTRIB);
    notify_inode(from->node, N_MOVE_SELF);
    release(to);
    return 0;
}

static void announce(struct dentry *d, struct inode *linked)
{
    if (linked)
        notify_inode(linked, N_ATTRIB);
    notify_entry(d, N_CREATE, 0);
}

static int change(struct task *t, uint64_t *a)
{
    static char first[PATHLEN], second[PATHLEN];
    struct lookup src, dst;
    unsigned nr = a[8];
    bool pair = nr == SYS_linkat || nr == SYS_renameat || nr == SYS_renameat2;
    int err = user_path(t, nr == SYS_symlinkat ? a[0] : a[1], first);
    if (err)
        return err;
    if (nr == SYS_symlinkat && !*first)
        return -ENOENT;
    if (pair || nr == SYS_unlinkat) {
        if (nr == SYS_linkat && (a[4] & ~0x1400UL))
            return -EINVAL;
        if (nr == SYS_linkat && !*first && (a[4] & 0x1000)) {
            struct file *f = getfile(t, a[0]);
            if (!f || !f->entry)
                return -EBADF;
            if (!own_capable(t, CAP_DAC_READ_SEARCH))
                return -ENOENT;
            src.entry = f->entry;
            src.mnt = f->mnt;
        } else {
            err = resolve(t, a[0], first, nr == SYS_linkat && (a[4] & 0x400), &src);
            if (err)
                return err;
        }
        if (nr == SYS_linkat ? !fs_hardlink(t, src.entry->node) : (err = fs_delete(t, src.entry)))
            return nr == SYS_linkat ? -EPERM : err;
        if (nr == SYS_unlinkat)
            return remove_entry(t, &src, a[2]);
    }
    const char *path = first;
    if (pair || nr == SYS_symlinkat) {
        err = user_path(t, pair ? a[3] : a[2], second);
        if (err)
            return err;
        path = second;
    }
    int fd = pair ? a[2] : nr == SYS_symlinkat ? a[1] : a[0];
    err = resolve(t, fd, path, false, &dst);
    if (err && (err != -ENOENT || !dst.parent))
        return err;
    struct dentry *parent = dst.entry ? dst.entry->parent : dst.parent;
    if (parent && !fs_access(t, parent->node, 2))
        return -EACCES;
    if ((nr == SYS_renameat || nr == SYS_renameat2) && dst.entry && (err = fs_delete(t, dst.entry)))
        return err;
    // Moving a directory elsewhere rewrites its ".." entry.
    if ((nr == SYS_renameat || nr == SYS_renameat2) && TYPE(src.entry) == DIR && parent &&
        parent != src.entry->parent && !fs_access(t, src.entry->node, 2))
        return -EACCES;
    if (nr == SYS_renameat2 && (a[4] & 2) && dst.entry && TYPE(dst.entry) == DIR && parent != src.entry->parent &&
        !fs_access(t, dst.entry->node, 2))
        return -EACCES;
    if (nr == SYS_renameat || nr == SYS_renameat2)
        return move(t, &src, &dst, nr == SYS_renameat ? 0 : a[4]);
    if (!err)
        return -EEXIST;
    if (dst.trailing && nr != SYS_mkdirat)
        return -ENOENT;
    struct inode *node = NULL;
    if (nr == SYS_linkat) {
        node = src.entry->node;
        if (node->sb != dst.parent->node->sb || (src.mnt && src.mnt != dst.mnt))
            return -EXDEV;
        if (TYPE(src.entry) == DIR)
            return -EPERM;
        if (!node->links)
            return -ENOENT;
    }
    if (dst.parent->node->sb->kind == CGROUPFS && !mnt_readonly(dst.mnt))
        return nr == SYS_mkdirat ? cgroup_mkdir(t, dst.parent, dst.name, a[2] & 0777 & ~t->proc->fs->umask) : -EPERM;
    if (!writable(dst.parent->node) || mnt_readonly(dst.mnt))
        return -EROFS;
    unsigned mode = nr == SYS_mkdirat ? DIR | fs_mode(t, dst.parent->node, a[2] & 01777) : LINK | 0777;
    if (nr == SYS_mknodat) {
        unsigned type = a[2] & 0170000 ? a[2] & 0170000 : REG;
        if (((type == CHR || type == BLK) && !capable(t, CAP_MKNOD) && !(type == CHR && !a[3])) || type == DIR)
            return -EPERM;
        if (type != CHR && type != BLK && type != FIFO && type != SOCK && type != REG)
            return -EINVAL;
        mode = type | fs_mode(t, dst.parent->node, a[2] & 07777);
    }
    struct dentry *d = create(dst.parent, dst.name, mode, node);
    if (!d)
        return -ENOMEM;
    if (!node && (err = fs_owner(t, d))) {
        detach(d);
        release(d);
        return err;
    }
    if (!node && (TYPE(d) == CHR || TYPE(d) == BLK))
        node_device(d->node, a[3]);
    if (dst.parent->node->ext) {
        err = ext_create(d, nr == SYS_symlinkat ? first : NULL);
        if (err) {
            detach(d);
            release(d);
        } else
            announce(d, node);
        return err;
    }
    if (nr == SYS_symlinkat) {
        err = resize(d->node, length(first));
        if (!err)
            err = inode_copy(d->node, 0, first, d->node->size, true);
        if (err) {
            detach(d);
            release(d);
            return err;
        }
    }
    announce(d, node);
    return 0;
}

long namespace_call(struct task *t, uint64_t *a)
{
    static char path[PATHLEN], buf[PATHLEN];
    unsigned nr = a[8];
    if (nr >= SYS_umount2 && nr <= SYS_pivot_root)
        return nr == SYS_umount2 ? umount_call(t, a) : nr == SYS_mount ? mount_call(t, a) : pivot_call(t, a);
    if (nr >= SYS_mknodat && nr <= SYS_renameat)
        return change(t, a);
    if (nr == SYS_renameat2)
        return change(t, a);
    if (nr == SYS_umask) // kernel/alone.c does this without a lock
        return __atomic_exchange_n(&t->proc->fs->umask, a[0] & 0777, __ATOMIC_RELAXED);
    if (nr == SYS_getcwd) {
        int n = path_at(t, t->proc->fs->cwdmnt, t->proc->fs->cwd, buf);
        if (n < 0)
            return n;
        if ((size_t)n >= a[1])
            return -ERANGE;
        return copy_to_user(&t->proc->mm->space, a[0], buf, n + 1) ? -EFAULT : n + 1;
    }
    struct dentry *d;
    struct mount *m = NULL;
    if (nr == SYS_fchdir) {
        struct file *f = getfile(t, a[0]);
        if (!f)
            return -EBADF;
        if (!(d = f->entry))
            return -ENOTDIR;
        m = f->mnt ? f->mnt : mount_of(t, d);
    } else {
        int err = user_path(t, a[nr == SYS_readlinkat], path);
        if (err)
            return err;
        if (nr == SYS_readlinkat && !*path) {
            struct file *f = getfile(t, a[0]);
            if (!f || !f->entry)
                return -EBADF;
            d = f->entry;
        } else {
            struct lookup r;
            err = lookup_path(t, nr == SYS_readlinkat ? (int)a[0] : CWD, path, nr != SYS_readlinkat, &r);
            if (err)
                return err;
            d = r.entry;
            m = r.mnt;
        }
    }
    if (nr == SYS_readlinkat) {
        if ((int)a[3] <= 0)
            return -EINVAL;
        int n = target(t, d, buf);
        if (n < 0)
            return n;
        if ((size_t)n > a[3])
            n = a[3];
        if (copy_to_user(&t->proc->mm->space, a[2], buf, n))
            return -EFAULT; // starts over if the page was cold
        accessed(d, 0);
        return n;
    }
    if (TYPE(d) != DIR)
        return -ENOTDIR;
    if (!fs_access(t, d->node, 1))
        return -EACCES;
    if (nr == SYS_chroot && !own_capable(t, CAP_SYS_CHROOT))
        return -EPERM;
    retain(d);
    struct fs *fs = t->proc->fs;
    struct dentry **slot = nr == SYS_chroot ? &fs->root : &fs->cwd;
    release(*slot);
    *slot = d;
    struct mount **at = nr == SYS_chroot ? &fs->rootmnt : &fs->cwdmnt, *old = *at;
    *at = mnt_get(m);
    mnt_put(old);
    return 0;
}
