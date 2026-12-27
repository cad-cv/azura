// New files and unlinkat under a share of the kernel lock, for regular files
// on ext4 and tmpfs. Sharers change the names of a directory only while they
// hold the lock of its inode. Whoever looks a name up takes no lock, so what
// goes away is freed by retire.
#include <kernel/share_file.h>
#include <kernel/disk.h>
#include <kernel/mount.h>
#include <kernel/ref.h>
#include <kernel/smp.h>
#include "ext4_share.h"

static bool open_dir(struct dentry *dir, struct mount *m)
{
    struct inode *n = dir->node;
    return share_plain(n) && TYPE(dir) == DIR && !n->extra && !mnt_readonly(m); // extra: ACLs to inherit
}

enum share create_shared(struct task *t, uint64_t *a, struct spot *at, struct mount *m, int fd)
{
    struct dentry *dir = at->dir;
    struct inode *parent = dir->node;
    if (!open_dir(dir, m) || !fs_access(t, parent, 2) || !names_room(dir, at->name))
        return SHARE_LEAVE;
    struct dentry *d = kmalloc(sizeof *d);
    struct inode *n = kmalloc(sizeof *n);
    struct file *f = kmalloc(sizeof *f);
    struct ext_inode *x = parent->ext ? kmalloc(sizeof *x) : NULL;
    bool ok = d && n && f && (x || !parent->ext);
    if (ok) {
        *n = (struct inode){.mode = REG | fs_mode(t, parent, a[3] & 07777), .sb = parent->sb, .refs = 1};
        // One owner is the name, the other one the description.
        *d = (struct dentry){.node = n, .parent = dir, .refs = 2};
        stamp(n, ACCESS | MODIFY | CHANGE);
        ok = !fs_owner(t, d);
        d->parent = NULL;
    }
    if (ok) {
        inode_lock(parent);
        ok = !dir->removed && !names_find(dir, at->name) && (!x || ext_create_shared(parent, n, x, at->name));
        if (ok) {
            if (!x)
                n->ino = node_number();
            unsigned flags = a[2];
            *f = (struct file){.entry = d, .flags = flags & 3};
            if (flags & 3)
                files_writer(f, 1);
            inode_edit(parent);
            attach(d, dir, at->name);
            inode_done(parent);
        }
        inode_unlock(parent);
    }
    if (!ok) {
        kfree(x);
        kfree(f);
        kfree(n);
        kfree(d);
        return SHARE_LEAVE;
    }
    share_install(t, fd, f, d, m, a[2]);
    a[0] = fd;
    return SHARE_DONE;
}

// Is the directory the only owner? Then nobody can become another one until
// this is taken back, see dentry_grab for the other side. The acquire half
// shows what the last writer did before it closed the file, so everything about
// the file has to be read after this.
static bool gone(struct dentry *d)
{
    __atomic_store_n(&d->removed, true, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return __atomic_load_n(&d->refs, __ATOMIC_ACQUIRE) == 1;
}

static bool sole(struct inode *n)
{
    return share_plain(n) && (n->mode & 0170000) == REG && n->links == 1 && n->refs == 1 && !n->maps && !n->swap &&
           !n->pinned && !n->marks && !n->extra;
}

enum share unlink_shared(struct task *t, struct frame *frame)
{
    uint64_t *a = frame->x;
    char path[256];
    struct spot at;
    struct dentry *d;
    struct mount *m;
    if (a[2] || !share_files(t) || !retire_room(3) || !share_path(t, a[1], path, sizeof path) ||
        resolve_fast(t, a[0], path, false, &d, &m, &at) || !at.dir || at.slash || !open_dir(at.dir, m))
        return SHARE_LEAVE;
    struct inode *n = d->node, *parent = at.dir->node;
    if (d->mounts || d->parent != at.dir || !sole(n) || fs_delete(t, d))
        return SHARE_LEAVE;
    inode_lock(parent);
    // A name that a mount covers is not the one that was found.
    bool ok = !at.dir->removed && names_find(at.dir, at.name) == d;
    if (ok && !(gone(d) && sole(n) && (n->ext ? ext_remove_shared(parent, n, d->name) : n->size <= PAGE_SIZE * 64))) {
        __atomic_store_n(&d->removed, false, __ATOMIC_RELAXED);
        ok = false;
    }
    if (ok) {
        struct ext_inode *x = n->ext;
        inode_edit(parent);
        detach(d);
        inode_done(parent);
        if (x)
            retire(x);
        else
            chunk_free_shared(n);
    }
    inode_unlock(parent);
    if (!ok)
        return SHARE_LEAVE;
    // Lookups that found it before may still read it.
    release(d->parent);
    retire(n);
    retire(d);
    a[0] = 0;
    return SHARE_DONE;
}
