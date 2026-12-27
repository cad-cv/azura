// mount(2), umount2 and pivot_root. Changes below a shared mount repeat in its
// peers and slaves: spread attaches a tree everywhere, collapse removes one.
#include <kernel/boot.h>
#include <kernel/cgroup.h>
#include <kernel/disk.h>
#include <kernel/driver.h>
#include <kernel/swap.h>
#include <kernel/mount.h>

enum { REMOUNT = 32, BIND = 4096, MOVE = 8192, REC = 16384, UNBINDABLE = 1 << 17, PRIVATE = 1 << 18,
       SLAVE = 1 << 19, SHARED = 1 << 20 };
#define PROPAGATION (UNBINDABLE | PRIVATE | SLAVE | SHARED)
#define RECEIVERS 256
static unsigned last_group;

static struct mntns *home(struct task *t)
{
    return (struct mntns *)t->ns->of[NS_MNT];
}

static bool admin(struct task *t)
{
    return ns_capable(t, home(t)->ns.owner, CAP_SYS_ADMIN);
}

static bool listed(const unsigned *groups, unsigned n, unsigned id)
{
    for (unsigned i = 0; id && i < n; i++)
        if (groups[i] == id)
            return true;
    return false;
}

// Mounts that repeat what happens to parent at this directory.
static unsigned receivers(struct mount *parent, struct dentry *covered, struct mount **out)
{
    unsigned groups[32] = {parent->group}, n = 1, found = 0;
    if (!parent->group)
        return 0;
    for (bool more = true; more;) {
        more = false;
        each_mount(m)
            if (m->group && n < 32 && listed(groups, n, m->master) && !listed(groups, n, m->group)) {
                groups[n++] = m->group;
                more = true;
            }
    }
    each_mount(m) if (m != parent && m->ns && found < RECEIVERS &&
                      (listed(groups, n, m->group) || listed(groups, n, m->master)) && dentry_below(covered, m->root))
        out[found++] = m;
    return found;
}

static int spread(struct mount *m, struct mount *parent, struct dentry *covered)
{
    static struct mount *to[RECEIVERS];
    unsigned n = receivers(parent, covered, to);
    if (parent->group)
        each_mount(p)
            if (mount_below(p, m) && !p->group)
                p->group = ++last_group;
    each_mount(p)
        if (mount_below(p, m))
            p->ns = parent->ns;
    for (unsigned i = 0; i < n; i++) {
        struct mount *copy = mount_copy(m, m->root, true, to[i]->ns);
        if (!copy)
            return -ENOMEM;
        each_mount(p) {
            if (!mount_below(p, copy))
                continue;
            if (to[i]->group != parent->group) {
                p->master = p->group;
                p->group = to[i]->group ? ++last_group : 0;
            }
            if (to[i]->ns->ns.owner != parent->ns->ns.owner) {
                p->locked = p->flags & (M_RO | M_NOSUID | M_NODEV | M_NOEXEC);
                p->pinned = true;
            }
        }
        mount_attach(copy, to[i], covered, to[i]->ns);
    }
    mount_attach(m, parent, covered, parent->ns);
    return 0;
}

static void collapse(struct mount *m)
{
    static struct mount *to[RECEIVERS];
    unsigned n = m->parent ? receivers(m->parent, m->covered, to) : 0;
    struct dentry *covered = m->covered;
    for (unsigned i = 0; i < n; i++) {
        struct mount *other = mount_at(to[i], covered);
        if (other && other->sb == m->sb && other->root == m->root)
            mount_detach(other);
    }
    mount_detach(m);
}

// Drop a tree nobody attached.
static void discard(struct mount *m)
{
    mount_detach(m);
}

static int graft(struct mount *m, struct lookup *at)
{
    int err = at->entry->removed ? -ENOENT : (TYPE(at->entry) == DIR) != (TYPE(m->root) == DIR) ? -ENOTDIR : 0;
    if (!err && at->mnt->ns == NULL)
        err = -EINVAL;
    if (!err)
        err = spread(m, at->mnt, at->entry);
    if (err)
        discard(m);
    return err;
}

static const char *option(const char *data, const char *name)
{
    size_t n = length(name);
    while (*data) {
        if (!memcmp(data, name, n) && data[n] == '=')
            return data + n + 1;
        while (*data && *data != ',')
            data++;
        data += *data == ',';
    }
    return NULL;
}

static unsigned long number(const char *s, unsigned base)
{
    unsigned long n = 0;
    while (*s >= '0' && *s < '0' + (char)base)
        n = n * base + *s++ - '0';
    unsigned shift = *s == 'k' || *s == 'K' ? 10 : *s == 'm' || *s == 'M' ? 20 : *s == 'g' || *s == 'G' ? 30 : 0;
    return *s == '%' ? ram_size / 100 * n : n << shift;
}

static int memory_options(struct task *t, struct superblock *sb, const char *data)
{
    struct inode *n = sb->root->node;
    const char *v;
    n->mode = DIR | 0755;
    n->uid = t->fsuid;
    n->gid = t->fsgid;
    if ((v = option(data, "mode")))
        n->mode = DIR | (number(v, 8) & 07777);
    if ((v = option(data, "size")))
        sb->limit = (number(v, 10) + PAGE_SIZE - 1) / PAGE_SIZE;
    if ((v = option(data, "uid")) && (n->uid = uid_in(t, number(v, 10))) == UINT32_MAX)
        return -EINVAL;
    if ((v = option(data, "gid")) && (n->gid = gid_in(t, number(v, 10))) == UINT32_MAX)
        return -EINVAL;
    return 0;
}

static struct dentry *terminals(struct superblock **sb)
{
    each_mount(m)
        if (m->sb->kind == DEVFS)
            for (struct dentry *d = m->sb->root->children; d; d = d->next)
                if (same(d->name, "pts")) {
                    *sb = m->sb;
                    return d;
                }
    return NULL;
}

static const struct { const char *name; enum fs_kind kind; bool anyone; } types[] = {
    {"tmpfs", TMPFS, true}, {"ramfs", TMPFS, true}, {"mqueue", TMPFS, true}, {"proc", PROCFS, true},
    {"sysfs", SYSFS, true}, {"devfs", DEVFS, false}, {"devtmpfs", DEVFS, false}, {"ext4", EXT4, false},
    {"cgroup2", CGROUPFS, true}, {"devpts", NSFS, true}};

static int create_mount(struct task *t, struct lookup *at, const char *type, const char *source, struct dentry *device,
                        char *data, unsigned flags)
{
    unsigned i = 0;
    while (i < sizeof types / sizeof *types && !same(types[i].name, type))
        i++;
    if (i == sizeof types / sizeof *types)
        return -ENODEV;
    enum fs_kind kind = types[i].kind;
    if (!types[i].anyone && !capable(t, CAP_SYS_ADMIN))
        return -EPERM;
    struct superblock *sb = NULL;
    struct dentry *root = NULL;
    int err = 0;
    if (same(type, "devpts")) {
        if (!(root = terminals(&sb)))
            return -ENODEV;
    } else if (kind == CGROUPFS) {
        root = cgroup_tree(t, &sb);
    } else {
        if (kind == PROCFS && !ns_capable(t, pidns_of(t)->ns.owner, CAP_SYS_ADMIN))
            return -EPERM;
        if (kind == EXT4 && (!device || device->node->device != VDA))
            return -ENODEV;
        if (kind == EXT4 && (disk_mounted() || swap_device()))
            return -EBUSY;
        if (!(sb = sb_new(kind, source)))
            return -ENOMEM;
        if (kind == PROCFS)
            sb->info = ns_get(&pidns_of(t)->ns);
        if ((sb->root = root = create(NULL, "", DIR | 0755, NULL)))
            root->node->sb = sb;
        if (root)
            err = kind == EXT4    ? ext_mount(root, flags & 1)
                  : kind == TMPFS ? memory_options(t, sb, data)
                                  : fs_populate(root, kind);
        if (same(type, "mqueue") || same(type, "ramfs"))
            sb->type = types[i].name;
        if (err || !root) {
            klog(KERN_ERR, "mount %s failed error=%d", at->entry->name, err ? err : -ENOMEM);
            sb_free(sb);
            return err ? err : -ENOMEM;
        }
        sb->noatime = flags & M_NOATIME;
    }
    if (kind == EXT4)
        flags &= ~M_RO; // the volume itself is read-only then
    struct mount *m = mount_new(sb, root, flags);
    if (!m) {
        if (!sb->mounts && kind != CGROUPFS)
            sb_free(sb);
        return -ENOMEM;
    }
    if (same(type, "devpts"))
        m->type = "devpts";
    err = graft(m, at);
    if (!err)
        klog(KERN_INFO, "mount %s on %s %s", type, at->entry->name, kind == EXT4 && !ext_writable ? "ro" : "rw");
    return err;
}

static int remount(struct mount *m, unsigned flags)
{
    if (m->locked & ~flags)
        return -EPERM;
    if (!(flags & BIND) && m->sb->kind == EXT4) {
        int err = ext_remount(flags & M_RO);
        if (err)
            return err;
        m->sb->noatime = flags & M_NOATIME;
        flags &= ~M_RO;
    }
    m->flags = flags & M_FLAGS;
    return 0;
}

static int propagation(struct mount *top, unsigned flags)
{
    if (flags & ~(PROPAGATION | REC | 0x8000) || __builtin_popcount(flags & PROPAGATION) != 1)
        return -EINVAL;
    each_mount(m) {
        if (m != top && (!(flags & REC) || !mount_below(m, top)))
            continue;
        m->unbindable = flags & UNBINDABLE;
        if (flags & SHARED) {
            if (!m->group)
                m->group = ++last_group;
            continue;
        }
        bool peers = false;
        each_mount(p)
            peers |= p != m && p->group == m->group;
        if (!(flags & SLAVE))
            m->master = 0;
        else if (m->group && peers)
            m->master = m->group;
        m->group = 0;
    }
    return 0;
}

static int bind(struct task *t, struct lookup *from, struct lookup *at, bool deep)
{
    if (from->mnt->unbindable || (!from->mnt->ns && from->entry->node->sb->kind != NSFS))
        return -EINVAL;
    if (!deep)
        each_mount(m)
            if (m->pinned && m->parent == from->mnt && dentry_below(m->covered, from->entry))
                return -EINVAL;
    struct mount *m = from->mnt->ns ? mount_copy(from->mnt, from->entry, deep, home(t))
                                    : mount_new(from->mnt->sb, from->entry, 0); // a namespace file
    if (!m)
        return -ENOMEM;
    m->pinned = false;
    return graft(m, at);
}

static int move(struct task *t, struct lookup *from, struct lookup *at)
{
    struct mount *m = from->mnt;
    if (from->entry != m->root || !m->parent || m->ns != home(t) || m->pinned || m->parent->group)
        return -EINVAL;
    if (at->entry->removed)
        return -ENOENT;
    if ((TYPE(at->entry) == DIR) != (TYPE(from->entry) == DIR))
        return -ENOTDIR;
    if (mount_below(at->mnt, m))
        return -ELOOP;
    bool top = at->mnt == init_mntns.root && at->entry == at->mnt->root;
    mount_unlink(m);
    int err = spread(m, at->mnt, at->entry);
    if (top) { // init took the disk over
        vfs_root = m->root;
        if (m->sb->kind == EXT4) {
            klog_legacy("[ext4] root=/dev/%s %s", disk_name, ext_writable ? "rw" : "ro");
            klog(KERN_INFO, "ext4 root %s", ext_writable ? "rw" : "ro");
        }
    }
    return err;
}

// Without a path the string stays empty.
static int text(struct task *t, uintptr_t at, char *out)
{
    *out = 0;
    return at ? user_path(t, at, out) : 0;
}

long mount_call(struct task *t, uint64_t *a)
{
    static char source[PATHLEN], path[PATHLEN], data[PATHLEN];
    char type[16] = "";
    struct lookup at, from = {0};
    unsigned flags = a[3];
    if ((flags & 0xffff0000) == 0xc0ed0000)
        flags &= 0xffff;
    if (!admin(t))
        return -EPERM;
    int err = user_path(t, a[1], path);
    if (!err)
        err = text(t, a[0], source);
    if (!err)
        err = lookup_path(t, CWD, path, true, &at);
    if (err)
        return err;
    if (at.mnt->ns != home(t))
        return -EINVAL;
    if (flags & REMOUNT)
        return at.entry == at.mnt->root ? remount(at.mnt, flags) : -EINVAL;
    if (flags & BIND) {
        err = lookup_path(t, CWD, source, true, &from);
        return err ? err : bind(t, &from, &at, flags & REC);
    }
    if (flags & PROPAGATION)
        return at.entry == at.mnt->root ? propagation(at.mnt, flags) : -EINVAL;
    if (flags & MOVE) {
        err = lookup_path(t, CWD, source, true, &from);
        return err ? err : move(t, &from, &at);
    }
    err = user_path(t, a[2], data);
    if (err)
        return err;
    if (length(data) >= sizeof type)
        return -ENODEV;
    memcpy(type, data, length(data) + 1);
    if (same(type, "ext4") && (err = lookup_path(t, CWD, source, true, &from)))
        return err;
    if ((err = text(t, a[4], data)))
        return err;
    if (t->user != &init_userns)
        flags |= M_NODEV;
    return create_mount(t, &at, type, *source ? source : type, from.entry, data, flags);
}

long umount_call(struct task *t, uint64_t *a)
{
    static char path[PATHLEN];
    struct lookup at;
    unsigned flags = a[1];
    if (flags & ~15u)
        return -EINVAL;
    if (!admin(t))
        return -EPERM;
    int err = user_path(t, a[0], path);
    if (!err)
        err = lookup_path(t, CWD, path, !(flags & 8), &at);
    if (err)
        return err;
    mount_follow(&at.mnt, &at.entry); // "." may lie below others
    struct mount *m = at.mnt;
    struct superblock *sb = m->sb;
    if (at.entry != m->root || m->ns != home(t) || m->pinned)
        return -EINVAL;
    if (!m->parent)
        return -EBUSY;
    if (!(flags & 2)) { // without MNT_DETACH nothing may use it
        if (m->refs > 1)
            return -EBUSY;
        if (sb->mounts == 1) {
            release(m->root); // the superblock keeps it
            bool busy = sb_busy(sb);
            retain(m->root);
            if (busy)
                return -EBUSY;
            if (sb->kind == EXT4 && !sb->info) {
                if (ext_unmount())
                    return -EIO;
                sb->info = sb; // written back
            }
        }
    }
    klog(KERN_INFO, "umount %s", m->covered->name);
    collapse(m);
    mount_reap();
    return 0;
}

// The old root moves to put, which lies below the new root or is the new root
// itself. Every process of the namespace that stood in the old root follows.
long pivot_call(struct task *t, uint64_t *a)
{
    static char path[PATHLEN];
    struct lookup new, put;
    if (!admin(t))
        return -EPERM;
    int err = user_path(t, a[0], path);
    if (!err)
        err = lookup_path(t, CWD, path, true, &new);
    if (!err)
        err = user_path(t, a[1], path);
    if (!err)
        err = lookup_path(t, CWD, path, true, &put);
    if (err)
        return err;
    struct mount *old = t->proc->fs->rootmnt, *m = new.mnt, *above = old->parent;
    struct dentry *covered = old->covered, *was = t->proc->fs->root;
    if (TYPE(new.entry) != DIR || TYPE(put.entry) != DIR)
        return -ENOTDIR;
    if (m == old || put.mnt == old)
        return -EBUSY;
    if (new.entry != m->root || was != old->root || !m->parent || m->pinned || m->ns != home(t) ||
        old->ns != home(t) || m->group || m->parent->group || (above && above->group) || !mount_below(put.mnt, m))
        return -EINVAL;
    if (new.entry->removed || put.entry->removed)
        return -ENOENT;
    mnt_get(above);
    retain(covered);
    m->pinned = old->pinned; // the place at the root stays, not what was there
    old->pinned = false;
    mount_unlink(m);
    if (above)
        mount_unlink(old);
    mount_attach(old, put.mnt, put.entry, home(t));
    mount_attach(m, above, covered, home(t));
    if (!above)
        home(t)->root = m;
    mnt_put(above);
    release(covered);
    for (unsigned i = 0; i < task_end; i++) {
        struct process *p = processes[i] ? processes[i]->proc : NULL;
        if (!p || !p->refs || processes[i] != p->head)
            continue;
        struct fs *fs = p->fs; // moved once, also if others share it
        for (unsigned cwd = 0; cwd < 2; cwd++) {
            struct dentry **d = cwd ? &fs->cwd : &fs->root;
            struct mount **at = cwd ? &fs->cwdmnt : &fs->rootmnt;
            if (*d != was || *at != old)
                continue;
            retain(m->root);
            mnt_get(m);
            *d = m->root;
            *at = m;
            release(was);
            mnt_put(old);
        }
    }
    return 0;
}
