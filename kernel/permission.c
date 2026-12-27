// Mode bits, ownership and sticky directory rules shared by every filesystem.
#include <kernel/disk.h>
#include <kernel/ns.h>
#include <kernel/xattr.h>

bool fs_group(struct task *t, struct inode *n)
{
    bool group = t->fsgid == n->gid;
    for (unsigned i = 0; i < t->ngroups; i++)
        group |= t->supplementary[i] == n->gid;
    return group;
}

// An ACL counts only for others than the owner, and only if the mode leaves
// the group class something.
// mask: 4 read, 2 write, 1 execute or search.
bool fs_access(struct task *t, struct inode *n, unsigned mask)
{
    if (!t->proc) // vfs_init before the first process
        return true;
    // The first class that matches decides, even if a later one allows more.
    if (t->fsuid != n->uid && n->extra && n->extra->acl[0] && (n->mode & 070)) {
        if (acl_check(t, n, mask))
            return true;
    } else if ((n->mode >> (t->fsuid == n->uid ? 6 : fs_group(t, n) ? 3 : 0) & mask) == mask)
        return true;
    bool dir = (n->mode & 0170000) == DIR;
    if ((dir || !(mask & 1) || (n->mode & 0111)) && inode_capable(t, n, CAP_DAC_OVERRIDE))
        return true;
    if ((dir ? !(mask & 2) : mask == 4) && inode_capable(t, n, CAP_DAC_READ_SEARCH))
        return true;
    // A process may list its own descriptors after its owner changed.
    if (dir && n->pid && n->sb->kind == PROCFS && !(mask & 2)) {
        struct task *owner = proc_task(n->pid);
        return owner && owner->proc == t->proc;
    }
    return false;
}

bool fs_owned(struct task *t, struct inode *n)
{
    return t->fsuid == n->uid || inode_capable(t, n, CAP_FOWNER);
}

unsigned fs_mode(struct task *t, struct inode *dir, unsigned mode)
{
    return dir->extra && dir->extra->acl[1] ? mode : mode & ~t->proc->fs->umask;
}

// New files take the group of a set-group-ID directory, subdirectories also
// the bit. A file must not become set-group-ID for a group it was not given.
int fs_owner(struct task *t, struct dentry *d)
{
    struct inode *parent = d->parent->node, *n = d->node;
    n->uid = t->fsuid;
    n->gid = t->fsgid;
    if (parent->mode & 02000) {
        n->gid = parent->gid;
        if (TYPE(d) == DIR)
            n->mode |= 02000;
        else if ((n->mode & 02010) == 02010 && !fs_group(t, n) && !inode_capable(t, n, CAP_FSETID))
            n->mode &= ~02000u;
    }
    return acl_inherit(parent, n);
}

// Removing or replacing a name. In a sticky directory only its owner and the
// owner of the file may do that.
int fs_delete(struct task *t, struct dentry *d)
{
    if (!d->parent)
        return 0;
    struct inode *dir = d->parent->node;
    if (!fs_access(t, dir, 3))
        return -EACCES;
    if ((dir->mode & 01000) && t->fsuid != d->node->uid && t->fsuid != dir->uid &&
        !inode_capable(t, d->node, CAP_FOWNER))
        return -EPERM;
    return 0;
}

// As with fs.protected_symlinks=1: in a sticky directory anybody can write
// to, links lead on only for their owner or if the directory's owner made them.
bool fs_follow(struct task *t, struct dentry *link)
{
    struct inode *dir = link->parent ? link->parent->node : NULL;
    return !t->proc || !dir || (dir->mode & 01002) != 01002 || t->fsuid == link->node->uid ||
           dir->uid == link->node->uid;
}

// As with fs.protected_hardlinks=1.
bool fs_hardlink(struct task *t, struct inode *n)
{
    return fs_owned(t, n) || ((n->mode & 0170000) == REG && !(n->mode & 04000) &&
                              (n->mode & 02010) != 02010 && fs_access(t, n, 6));
}

static unsigned stripped(struct task *t, struct inode *n)
{
    unsigned mode = n->mode & ~04000u;
    if ((mode & 02010) == 02010 || (!fs_group(t, n) && !inode_capable(t, n, CAP_FSETID)))
        mode &= ~02000u;
    return mode;
}

// Changing the contents of a program takes its set-ID bits away, and its
// capabilities even if root does it.
int fs_strip(struct task *t, struct inode *n)
{
    int err = (n->mode & 0170000) == REG ? caps_clear(n) : 0;
    if (err)
        return err;
    if ((n->mode & 06000) && (n->mode & 0170000) == REG && !inode_capable(t, n, CAP_FSETID))
        n->mode = stripped(t, n);
    return 0;
}

int fs_chmod(struct task *t, struct dentry *d, unsigned mode)
{
    struct inode *n = d->node;
    // Reached by AT_SYMLINK_NOFOLLOW or an O_PATH descriptor of a link.
    if (TYPE(d) == LINK)
        return -EOPNOTSUPP;
    if (!fs_owned(t, n))
        return -EPERM;
    if (!fs_group(t, n) && !inode_capable(t, n, CAP_FSETID))
        mode &= ~02000u;
    stamp(n, CHANGE);
    if (n->extra && n->extra->acl[0])
        return acl_chmod(n, TYPE(d) | (mode & 07777));
    n->mode = TYPE(d) | (mode & 07777);
    return ext_save(n);
}

int fs_chown(struct task *t, struct dentry *d, unsigned uid, unsigned gid)
{
    struct inode *n = d->node, want = {.gid = gid};
    bool owner = t->fsuid == n->uid;
    if (!inode_capable(t, n, CAP_CHOWN) &&
        ((uid != UINT32_MAX && (!owner || uid != n->uid)) ||
         (gid != UINT32_MAX && (!owner || (gid != n->gid && !fs_group(t, &want))))))
        return -EPERM;
    if (TYPE(d) != DIR && TYPE(d) != LINK) {
        int err = caps_clear(n);
        if (err)
            return err;
        n->mode = stripped(t, n);
    }
    if (uid != UINT32_MAX)
        n->uid = uid;
    if (gid != UINT32_MAX)
        n->gid = gid;
    stamp(n, CHANGE);
    return ext_save(n);
}
