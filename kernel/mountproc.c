// What /proc/PID/mounts and mountinfo show of a mount namespace.
#include <kernel/driver.h>
#include <kernel/cgroup.h>
#include <kernel/disk.h>
#include <kernel/mount.h>

static void name(const char *s) // spaces and backslashes in octal, as fstab wants
{
    char part[64];
    unsigned n = 0;
    for (;; s++) {
        if (!*s || n > sizeof part - 5) {
            part[n] = 0;
            emit("%s", part);
            n = 0;
            if (!*s)
                return;
        }
        if (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\\') {
            part[n++] = '\\';
            part[n++] = '0' + (*s >> 6);
            part[n++] = '0' + (*s >> 3 & 7);
            part[n++] = '0' + (*s & 7);
        } else
            part[n++] = *s;
    }
}

static void options(struct mount *m, bool readonly)
{
    emit("%s%s%s%s%s", readonly ? "ro" : "rw", m->flags & M_NOSUID ? ",nosuid" : "", m->flags & M_NODEV ? ",nodev" : "",
         m->flags & M_NOEXEC ? ",noexec" : "", m->flags & M_NOATIME ? ",noatime" : ",relatime");
}

static bool fixed(struct superblock *sb)
{
    return sb->readonly || sb->kind == SYSFS || (sb->kind == EXT4 && !ext_writable);
}

static void inner(struct task *reader, struct mount *m)
{
    static char path[PATHLEN];
    if (m->sb->kind == NSFS) {
        ns_name(m->root, path);
        emit("%s", path);
        return;
    }
    if (m->sb->kind == CGROUPFS) {
        cgroup_path(cgroup_node(m->root), ((struct cgroupns *)reader->ns->of[NS_CGROUP])->root, path);
        name(path);
        return;
    }
    unsigned pos = PATHLEN - 1;
    path[pos] = 0;
    for (struct dentry *d = m->root; d->parent; d = d->parent) {
        unsigned n = length(d->name);
        if (pos <= n)
            break;
        memcpy(path + (pos -= n), d->name, n);
        path[--pos] = '/';
    }
    name(path[pos] ? path + pos : "/");
}

static void line(struct task *reader, struct task *t, struct mount *m, bool info)
{
    static const char *const types[] = {"tmpfs", "devtmpfs", "proc", "ext4", "sysfs", "tmpfs", "cgroup2", "nsfs"};
    static char path[PATHLEN];
    // Relative to the root of t. What it cannot reach is not listed.
    if (path_at(t, m, m->root, path) < 0)
        return;
    const char *type = m->type ? m->type : m->sb->type ? m->sb->type : types[m->sb->kind];
    if (info) {
        emit("%u %u %u:%u ", m->id, m->parent ? m->parent->id : m->id, DEVICE_MAJOR(m->sb->dev),
             DEVICE_MINOR(m->sb->dev));
        inner(reader, m);
        emit(" ");
        name(path);
        emit(" ");
        options(m, m->flags & M_RO);
        if (m->group)
            emit(" shared:%u", m->group);
        if (m->master)
            emit(" master:%u", m->master);
        if (m->unbindable)
            emit(" unbindable");
        emit(" - %s ", type);
        name(m->type ? m->type : m->sb->source);
        emit(" %s\n", fixed(m->sb) ? "ro" : "rw");
        return;
    }
    name(m->type ? m->type : m->sb->source);
    emit(" ");
    name(path);
    emit(" %s ", type);
    options(m, (m->flags & M_RO) || fixed(m->sb));
    emit(" 0 0\n");
}

// The root comes first, wherever it was mounted.
void proc_mounts(struct task *reader, struct task *t, const char *file)
{
    bool info = same(file, "mountinfo");
    struct mount *root = t->proc->fs->rootmnt;
    if (!root || !t->ns)
        return;
    line(reader, t, root, info);
    each_mount(m)
        if (m != root && m->ns && &m->ns->ns == t->ns->of[NS_MNT] && mount_below(m, root))
            line(reader, t, m, info);
}
