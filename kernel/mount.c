// The table of mounts and superblocks and the steps across mount points.
// Positions are pairs of mount and dentry: mount_follow goes down through what
// covers a dentry, mount_ascend to "..", path_at names a position.
// A mount lives while attached, open, a working directory or a parent.
#include <kernel/share.h>
#include <kernel/smp.h>
#include <kernel/cgroup.h>
#include <kernel/boot.h>
#include <kernel/driver.h>
#include <kernel/disk.h>
#include <kernel/mount.h>
#include <kernel/notify.h>
#include <kernel/nodefs.h>

#define MAX_MOUNTS 4096
struct mount *mounts;
static struct mount **tail = &mounts; // parents tend to come first
static struct superblock *supers;
static unsigned count, volumes;
struct mntns init_mntns = {.ns = {.refs = 1, .kind = NS_MNT, .ino = 0xf0000000, .owner = &init_userns}};

bool disk_mounted(void)
{
    return volumes;
}

#define FIRST_DEV 8 // memfd, sysvshm, ns and cgroupfs have fixed numbers below
struct superblock *sb_new(enum fs_kind kind, const char *source)
{
    static unsigned serial;
    struct superblock *sb = kmalloc(sizeof *sb);
    if (!sb)
        return NULL;
    // e2fsck compares st_dev with the st_rdev of the disk.
    *sb = (struct superblock){.kind = kind, .next = supers};
    sb->dev = kind == EXT4 ? DEVICE(disk_info->major, disk_info->minor) : FIRST_DEV + serial++ % (256 - FIRST_DEV);
    for (unsigned i = 0; source[i] && i < sizeof sb->source - 1; i++)
        sb->source[i] = source[i];
    volumes += kind == EXT4;
    supers = sb;
    return sb;
}

static void each(enum fs_kind kind, void (*visit)(struct dentry *, const void *), const void *arg)
{
    for (struct superblock *sb = supers; sb; sb = sb->next)
        if (sb->root && sb->kind == kind)
            visit(sb->root, arg);
}

void devfs_each(void (*visit)(struct dentry *, const void *), const void *arg)
{
    each(DEVFS, visit, arg);
}

void sysfs_each(void (*visit)(struct dentry *, const void *), const void *arg)
{
    each(SYSFS, visit, arg);
}

void sb_free(struct superblock *sb)
{
    struct superblock **p = &supers;
    while (*p != sb)
        p = &(*p)->next;
    *p = sb->next;
    while (sb->root && sb->root->children) {
        struct dentry *d = sb->root->children;
        while (d->children)
            d = d->children;
        detach(d);
        release(d);
    }
    if (sb->kind == EXT4) {
        volumes--;
        journal_unload();
        cache_drop();
    }
    release(sb->root);
    if (sb->kind == PROCFS)
        ns_put(sb->info);
    kfree(sb);
}

// Each attached child pins its parent. Walk iteratively for deep disk trees.
bool sb_busy(struct superblock *sb)
{
    if (sb->kind == EXT4 && ext_orphans)
        return true;
    struct dentry *root = sb->root, *d = root;
    if (sb->kind == CGROUPFS || sb->kind == NSFS)
        return false;
    for (;;) {
        unsigned refs = 1;
        for (struct dentry *c = d->children; c; c = c->next)
            refs++;
        if (d->refs != refs)
            return true;
        if (d->children) {
            d = d->children;
            continue;
        }
        while (d != root && !d->next)
            d = d->parent;
        if (d == root)
            return false;
        d = d->next;
    }
}

// The last mount is gone. Mapped files may still hold the tree, then
// mount_reap tries again later.
static bool sb_retire(struct superblock *sb)
{
    if (sb->kind == CGROUPFS || sb->kind == NSFS || sb_busy(sb))
        return false;
    if (sb->kind == EXT4 && !sb->info && ext_unmount())
        klog(KERN_ERR, "umount: the last writes failed");
    notify_unmount(sb);
    sb_free(sb);
    return true;
}

void mount_reap(void)
{
    for (struct superblock *sb = supers, *next; sb; sb = next) {
        next = sb->next;
        if (!sb->mounts && sb->root)
            sb_retire(sb);
    }
}

struct mount *mount_new(struct superblock *sb, struct dentry *root, unsigned flags)
{
    static unsigned serial;
    struct mount *m = count < MAX_MOUNTS ? kmalloc(sizeof *m) : NULL;
    if (!m)
        return NULL;
    *m = (struct mount){.sb = sb, .root = root, .refs = 1, .id = ++serial, .flags = flags & M_FLAGS};
    retain(root);
    sb->mounts++;
    count++;
    *tail = m;
    tail = &m->next;
    return m;
}

static void mnt_late(void *m) { mnt_put(m); } // looks again, somebody may have found it meanwhile

void mnt_last(struct mount *m)
{
    if (!cpu_exclusive()) {
        share_later(mnt_late, m);
        return;
    }
    m->refs = 0;
    mnt_free(m);
}

void mnt_free(struct mount *m)
{
    struct mount **p = &mounts;
    while (*p != m)
        p = &(*p)->next;
    *p = m->next;
    if (tail == &m->next)
        tail = p;
    count--;
    struct superblock *sb = m->sb;
    release(m->root);
    kfree(m);
    if (!--sb->mounts)
        sb_retire(sb);
    else if (sb->kind == CGROUPFS && sb->mounts == 1)
        cgroup_unmounted();
}

bool mnt_readonly(struct mount *m)
{
    return m && ((m->flags & M_RO) || m->sb->readonly);
}

void mount_attach(struct mount *m, struct mount *parent, struct dentry *covered, struct mntns *ns)
{
    m->ns = ns;
    m->parent = mnt_get(parent);
    m->covered = covered;
    if (covered) {
        retain(covered);
        covered->mounts++;
        covered->node->sb->covers++;
    }
}

void mount_unlink(struct mount *m)
{
    struct mount *parent = m->parent;
    struct dentry *covered = m->covered;
    m->ns = NULL;
    m->parent = NULL;
    m->covered = NULL;
    if (covered) {
        covered->mounts--;
        covered->node->sb->covers--;
        release(covered);
    }
    mnt_put(parent);
}

struct mount *mount_at(struct mount *parent, struct dentry *d)
{
    if (!d->mounts)
        return NULL;
    each_mount(m)
        if (m->covered == d && m->parent == parent)
            return m;
    return NULL;
}

void mount_descend(struct mount **m, struct dentry **d)
{
    struct mount *top;
    while ((top = mount_at(*m, *d))) {
        *m = top;
        *d = top->root;
    }
}

bool dentry_below(struct dentry *d, struct dentry *top)
{
    while (d && d != top)
        d = d->parent;
    return d;
}

bool mount_below(struct mount *m, struct mount *top)
{
    while (m && m != top)
        m = m->parent;
    return m;
}

// "..", which never leaves the root of the process. A directory that was
// moved out of a bind mount has no way up.
void mount_ascend(struct task *t, struct mount **m, struct dentry **d)
{
    struct dentry *root = t->proc ? t->proc->fs->root : t->root;
    struct mount *top = t->proc ? t->proc->fs->rootmnt : NULL;
    while (*d != root || (top && *m != top)) {
        if (!*m || *d != (*m)->root) {
            if (*m && (*m)->root->parent && !dentry_below(*d, (*m)->root))
                return;
            if ((*d)->parent)
                *d = (*d)->parent;
            break;
        }
        if (!(*m)->parent)
            break; // back up to what covers this root
        *d = (*m)->covered;
        *m = (*m)->parent;
    }
    mount_follow(m, d);
}

// Procfs makes its dentries for one call. Find the one a mount keeps.
struct dentry *mount_pinned(struct dentry *d)
{
    each_mount(m) {
        struct dentry *c = m->covered;
        if (c && c != d && c->node->sb == d->node->sb && c->node->ino == d->node->ino &&
            c->node->pid == d->node->pid && same(c->name, d->name))
            return c;
    }
    return d;
}

int path_at(struct task *t, struct mount *m, struct dentry *d, char *out)
{
    static char path[PATHLEN];
    unsigned pos = PATHLEN - 1;
    struct dentry *root = t->proc ? t->proc->fs->root : t->root;
    struct mount *top = t->proc ? t->proc->fs->rootmnt : NULL;
    while (d != root || (top && m != top)) {
        if (m && d == m->root && m->parent) {
            d = m->covered;
            m = m->parent;
            continue;
        }
        if (d->removed || !d->parent || (m && d == m->root))
            return -ENOENT;
        unsigned n = length(d->name);
        if (pos <= n)
            return -ENAMETOOLONG;
        pos -= n;
        memcpy(path + pos, d->name, n);
        path[--pos] = '/';
        d = d->parent;
    }
    if (pos == PATHLEN - 1)
        path[--pos] = '/';
    memcpy(out, path + pos, PATHLEN - pos);
    return PATHLEN - pos - 1;
}

// Mappings and programs remember a dentry only. Choose a mount that shows it,
// if possible one the task can reach.
struct mount *mount_of(struct task *t, struct dentry *d)
{
    struct mount *home = t->proc ? t->proc->fs->rootmnt : NULL, *found = NULL;
    if (home && home->sb == d->node->sb && dentry_below(d, home->root))
        return home;
    struct dentry *top = d;
    while (top->parent)
        top = top->parent;
    each_mount(m) {
        if (m->root != top && (m->sb != d->node->sb || !dentry_below(d, m->root)))
            continue;
        if (home && m->ns == home->ns && mount_below(m, home))
            return m;
        found = found ? found : m;
    }
    return found;
}

int path_of(struct task *t, struct dentry *d, char *out)
{
    return d ? path_at(t, mount_of(t, d), d, out) : -ENOENT;
}
