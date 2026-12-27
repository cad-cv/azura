// Times of inodes and iterative path resolution, see names.c for the names.
// resolve also returns the parent of a missing final component for creation.
#include <kernel/disk.h>
#include <kernel/mount.h>
#include <kernel/xattr.h>
#include <kernel/notify.h>
#include <kernel/fast.h>
#include <kernel/smp.h>

size_t length(const char *s)
{
    size_t n = 0;
    while (s[n])
        n++;
    return n;
}

bool same(const char *a, const char *b)
{
    while (*a && *a == *b)
        a++, b++;
    return *a == *b;
}

int user_path(struct task *t, uintptr_t p, char *buf)
{
    long n = string_from_user(&t->proc->mm->space, buf, p, PATHLEN);
    return n < 0 ? n : n == PATHLEN && buf[n - 1] ? -ENAMETOOLONG : 0;
}

void stamp(struct inode *n, unsigned mask)
{
    uint64_t now = realtime_offset() + monotonic_ns();
    for (unsigned i = 0; i < 3; i++) {
        if (!(mask & (1u << i)))
            continue;
        n->times[2*i] = now / 1000000000;
        n->times[2*i+1] = now % 1000000000;
    }
}


// Linux' relatime: save a new access time only if the old one is not later
// than the last change, or a day old. A reader then sees that it was read.
bool access_due(struct dentry *d, unsigned flags, long now)
{
    struct inode *n = d ? d->node : NULL;
    if (!n || !n->sb || (flags & O_NOATIME) || n->sb->noatime || (n->sb->kind != TMPFS && n->sb->kind != EXT4))
        return false;
    long *at = n->times, *mt = at + 2, *ct = at + 4;
    bool newer = (at[0] > mt[0] || (at[0] == mt[0] && at[1] > mt[1])) &&
                 (at[0] > ct[0] || (at[0] == ct[0] && at[1] > ct[1]));
    return !(newer && now - at[0] < 86400) && !(n->ext && !ext_writable);
}

void accessed(struct dentry *d, unsigned flags)
{
    if (!access_due(d, flags, (realtime_offset() + monotonic_ns()) / 1000000000))
        return;
    stamp(d->node, ACCESS);
    ext_save(d->node);
}

int target(struct task *t, struct dentry *d, char *out)
{
    if (TYPE(d) != LINK)
        return -EINVAL;
    if (d->node->sb->kind == PROCFS)
        return proc_link(t, d, out);
    if (d->node->device == DEV_FD) {
        memcpy(out, "/proc/self/fd", 14);
        return 13;
    }
    if (inode_copy(d->node, 0, out, d->node->size, false))
        return -EIO;
    out[d->node->size] = 0;
    return d->node->size;
}

// SVC is serialized. Alternate buffers keep symlink expansion off the EL1 stack.
int resolve(struct task *t, int fd, const char *path, bool follow, struct lookup *r)
{
    static char expanded[2][PATHLEN];
    unsigned hops = 0;
    *r = (struct lookup){0};
    if (!*path)
        return -ENOENT;
    struct dentry *d = (t->proc ? t->proc->fs->cwd : t->cwd);
    struct mount *m = t->proc ? t->proc->fs->cwdmnt : init_mntns.root;
    if (*path != '/' && fd != CWD) {
        struct file *f = getfile(t, fd);
        if (!f)
            return -EBADF;
        d = f->entry;
        if (!d)
            return -ENOTDIR;
        m = f->mnt ? f->mnt : mount_of(t, d);
    }
    for (;;) {
        if (*path == '/') {
            d = (t->proc ? t->proc->fs->root : t->root);
            m = t->proc ? t->proc->fs->rootmnt : init_mntns.root;
        }
        while (*path == '/')
            path++;
        if (!*path)
            break;
        if (TYPE(d) != DIR)
            return -ENOTDIR;
        if (!fs_access(t, d->node, 1))
            return -EACCES;
        unsigned n = 0;
        while (*path && *path != '/') {
            if (n == 255)
                return -ENAMETOOLONG;
            r->name[n++] = *path++;
        }
        r->name[n] = 0;
        bool slash = *path == '/';
        while (*path == '/')
            path++;
        r->trailing = slash && !*path;
        if (same(r->name, "."))
            continue;
        if (same(r->name, "..")) {
            // chroot leaves cwd and open directory fds outside the new root.
            mount_ascend(t, &m, &d);
            continue;
        }
        int err = ext_names(d);
        if (err)
            return err;
        struct dentry *child = d->node->sb->kind == PROCFS ? proc_lookup(t, d, r->name) : names_find(d, r->name);
        if (!child) {
            r->mnt = m;
            if (!*path && !d->removed)
                r->parent = d;
            return -ENOENT;
        }
        struct mount *over = m;
        if (child->node->sb->covers && child->node->sb->kind == PROCFS)
            child = mount_pinned(child);
        if (child->mounts)
            mount_follow(&over, &child);
        if (TYPE(child) == LINK && (follow || *path)) {
            if (!fs_follow(t, child))
                return -EACCES;
            if (child->node->pid && !task_access(t, proc_task(child->node->pid)))
                return -EACCES;
            if (child->node->sb->kind == PROCFS) {
                struct file *f = proc_file(child);
                if (f && !f->entry && !slash) {
                    r->anonymous = f;
                    r->entry = child;
                    r->mnt = over;
                    return 0;
                }
                // The object itself, whatever its path is now.
                if (proc_jump(t, child, &m, &d)) {
                    if (slash && TYPE(d) != DIR)
                        return -ENOTDIR;
                    continue;
                }
            }
            if (hops == 40)
                return -ELOOP;
            char *buf = expanded[hops++ % 2];
            int len = target(t, child, buf);
            if (len <= 0)
                return len ? len : -ENOENT;
            if (slash) {
                size_t rest = length(path);
                if (len + 1 + rest >= PATHLEN)
                    return -ENAMETOOLONG;
                buf[len] = '/';
                memcpy(buf + len + 1, path, rest + 1);
            }
            path = buf;
            continue;
        }
        d = child;
        m = over;
        if (slash && TYPE(d) != DIR)
            return -ENOTDIR;
    }
    r->entry = d;
    r->mnt = m;
    return 0;
}

// resolve for the common case: no links and nothing in procfs. Returns 1 if
// the path is not that simple. at gets the last name and its directory, which
// is NULL for a path that ends in a directory it only passed through.
int resolve_fast(struct task *t, int fd, const char *path, bool follow, struct dentry **out, struct mount **mnt,
                 struct spot *at)
{
    struct dentry *d = t->proc->fs->cwd;
    struct mount *m = t->proc->fs->cwdmnt;
    at->dir = NULL;
    if (*path != '/' && fd != CWD) {
        struct file *f = getfile(t, fd);
        if (!f || !(d = f->entry))
            return 1;
        m = f->mnt ? f->mnt : mount_of(t, d);
    }
    if (*path == '/') {
        d = t->proc->fs->root;
        m = t->proc->fs->rootmnt;
    }
    for (;;) {
        while (*path == '/')
            path++;
        if (!*path)
            break;
        if (d->node->sb->kind == PROCFS)
            return 1;
        if (TYPE(d) != DIR)
            return -ENOTDIR;
        if (!fs_access(t, d->node, 1))
            return -EACCES;
        char *name = at->name;
        unsigned n = 0;
        while (*path && *path != '/')
            name[n++] = *path++; // the whole path is shorter
        name[n] = 0;
        at->dir = NULL;
        if (same(name, "."))
            continue;
        if (same(name, "..")) {
            mount_ascend(t, &m, &d);
            continue;
        }
        if (!ext_ready(d))
            return 1;
        struct dentry *child = names_find(d, name);
        at->slash = *path;
        if (!*path || child)
            at->dir = d;
        if (!child) {
            *mnt = m;
            return -ENOENT;
        }
        d = child;
        if (d->mounts)
            mount_follow(&m, &d);
        if (TYPE(d) == LINK && (follow || *path))
            return 1;
        if (*path && TYPE(d) != DIR)
            return -ENOTDIR;
    }
    *out = d;
    *mnt = m;
    return 0;
}

int lookup(struct task *t, int fd, const char *path, bool follow, struct dentry **out)
{
    struct lookup r;
    int err = lookup_path(t, fd, path, follow, &r);
    *out = r.entry;
    return err;
}

int lookup_path(struct task *t, int fd, const char *path, bool follow, struct lookup *r)
{
    // A terminal slash requires traversing the last component as a directory.
    // Mutations call resolve directly so unlink("link/") cannot remove its target.
    size_t len = length(path);
    return resolve(t, fd, path, follow || (len && path[len - 1] == '/'), r);
}
