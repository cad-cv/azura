// open and close of regular files and directories under a share of the kernel
// lock. Only for a process with one thread, whose descriptors nobody else can
// change. What creates or cuts a file is in kernel/share_name.c or leaves.
#include <kernel/share_file.h>
#include <kernel/disk.h>
#include <kernel/mount.h>
#include <kernel/notify.h>
#include <kernel/ref.h>
#include <kernel/smp.h>

#define NOCTTY 0400
#define LARGE 0500000 // O_LARGEFILE, on every architecture that or O_NOFOLLOW
#define KNOWN (3 | O_CREAT | O_EXCL | O_NOFOLLOW | O_DIRECTORY | CLOEXEC | NONBLOCK | APPEND | LARGE | NOCTTY)

// Nobody parks in the middle of a change to a file system, watches files or has
// left something to clean up for the ordinary path.
bool share_files(struct task *t)
{
    return !disk_owner && !notify_active() && !ext_dead && !ext_crowded && t->proc->files;
}

// Data on tmpfs or ext4, or a directory of these.
bool share_plain(struct inode *n)
{
    unsigned type = n->mode & 0170000;
    return (type == REG || type == DIR) && n->device == NORMAL && n->sb &&
           (n->sb->kind == TMPFS || n->sb->kind == EXT4) && !n->show;
}

bool share_path(struct task *t, uintptr_t from, char *path, size_t len)
{
    struct space *s = &t->proc->mm->space;
    space_lock(s); // another thread may unmap it
    bool ok = user_fast_string(s, path, from, len);
    space_unlock(s);
    return ok && *path;
}

int share_slot(struct task *t)
{
    struct process *p = t->proc;
    unsigned most = p->capacity < p->fd_limit ? p->capacity : p->fd_limit;
    for (unsigned fd = 0; p->refs == 1 && fd < most; fd++)
        if (!p->files[fd])
            return fd;
    return -1;
}

// The last step of an open that cannot fail any more. f has the reference to
// the name already.
void share_install(struct task *t, int fd, struct file *f, struct dentry *d, struct mount *m, unsigned flags)
{
    struct process *p = t->proc;
    *f = (struct file){.entry = d, .mnt = mnt_get(m), .refs = 1, .opened = true,
                       .flags = flags & ~(CLOEXEC | O_CREAT | O_EXCL | O_TRUNC)};
    p->files[fd] = f;
    p->high_count += fd >= INLINE_FDS;
    uint64_t bit = 1UL << fd % 64;
    p->cloexec[fd / 64] = (p->cloexec[fd / 64] & ~bit) | (flags & CLOEXEC ? bit : 0);
}

// An open for writing and a program that starts from the file exclude each
// other under the lock of the inode.
static bool may_write(struct inode *n, struct file *f)
{
    inode_lock(n);
    bool free = !n->swap && !n->maps;
    if (free)
        files_writer(f, 1);
    inode_unlock(n);
    return free;
}

enum share open_shared(struct task *t, struct frame *frame)
{
    uint64_t *a = frame->x;
    char path[256];
    struct spot at;
    struct dentry *d;
    struct mount *m;
    unsigned flags = a[2], write = flags & 3;
    int fd;
    if ((flags & ~KNOWN) || write == 3 || !share_files(t) || !retire_room(4) || (fd = share_slot(t)) < 0 ||
        !share_path(t, a[1], path, sizeof path))
        return SHARE_LEAVE;
    int err = resolve_fast(t, a[0], path, !(flags & O_NOFOLLOW) && (flags & (O_CREAT | O_EXCL)) != (O_CREAT | O_EXCL),
                           &d, &m, &at);
    if (err == -ENOENT && at.dir && !at.slash && (flags & O_CREAT) && !(flags & O_DIRECTORY))
        return create_shared(t, a, &at, m, fd);
    if (err || at.slash || !share_plain(d->node))
        return SHARE_LEAVE;
    struct inode *n = d->node;
    bool dir = TYPE(d) == DIR;
    if ((flags & O_CREAT) && ((flags & O_DIRECTORY) || (flags & O_EXCL) || dir))
        return SHARE_LEAVE;
    if (dir ? write : flags & O_DIRECTORY)
        return SHARE_LEAVE;
    if (write && ((n->ext && !ext_writable) || mnt_readonly(m)))
        return SHARE_LEAVE;
    if (!fs_access(t, n, write == 1 ? 2 : write ? 6 : 4))
        return SHARE_LEAVE;
    struct file *f = kmalloc(sizeof *f);
    if (!f)
        return SHARE_LEAVE;
    if (!dentry_grab(d)) {
        kfree(f);
        return SHARE_LEAVE;
    }
    *f = (struct file){.entry = d, .flags = write};
    if (write && !may_write(n, f)) {
        release(d);
        kfree(f);
        return SHARE_LEAVE;
    }
    share_install(t, fd, f, d, m, flags);
    a[0] = fd;
    return SHARE_DONE;
}

// The last user of a file without a name leaves, that frees its contents.
enum share close_shared(struct task *t, struct frame *frame)
{
    uint64_t *a = frame->x;
    struct file *f = t->proc->refs == 1 && (unsigned)a[0] < t->proc->capacity ? getfile(t, a[0]) : NULL;
    if (!f || !f->entry || !share_files(t) || !share_plain(f->entry->node) || f->edges || f->ops || f->watch ||
        (f->flags & PATH_ONLY) || !locks_none(t, f) || !locks_none(NULL, f) ||
        __atomic_load_n(&f->entry->refs, __ATOMIC_RELAXED) == 1 || f->entry->removed)
        return SHARE_LEAVE;
    a[0] = close_fd(t, a[0]);
    return SHARE_DONE;
}
