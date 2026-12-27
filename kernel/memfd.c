// memfd_create and file seals. The file is a memory inode without a name in any
// directory, its seals are in the inode's arg. memfd_refuses is asked before a
// write, a new size or a shared writable mapping.
#include <kernel/ns.h>
#include <kernel/user.h>
#include <kernel/vfs.h>

enum { SEAL = 1, SHRINK = 2, GROW = 4, WRITE = 8, FUTURE = 16 };
static struct superblock files = {.kind = SHMFS, .dev = 1, .source = "tmpfs", .mounts = 1};

long memfd_call(struct task *t, uintptr_t name, unsigned flags)
{
    struct dentry *d = create(NULL, "", REG | 0777, NULL);
    if (!d)
        return -ENOMEM;
    long n = -EFAULT, err = flags & ~0x1fu || (flags & 24) == 24 ? -EINVAL : 0; // no huge pages
    memcpy(d->name, "memfd:", 6);
    for (unsigned i = 6; !err && n; i++) {
        if (i == 256)
            err = -EINVAL;
        else if (copy_from_user(&t->proc->mm->space, d->name + i, name + i - 6, 1))
            err = -EFAULT;
        else
            n = d->name[i];
    }
    d->node->sb = &files;
    d->node->arg = flags & 10 ? 0 : SEAL; // ALLOW_SEALING or NOEXEC_SEAL
    if (flags & 8)
        d->node->mode = REG | 0666;
    d->node->uid = t->fsuid;
    d->node->gid = t->fsgid;
    d->node->links = 0;
    d->removed = true;
    if (!err)
        err = install(t, d, 2 | (flags & 1 ? CLOEXEC : 0));
    release(d);
    return err;
}

bool memfd_refuses(struct inode *n, size_t size, bool data)
{
    return n->sb == &files && ((data && (n->arg & (WRITE | FUTURE))) || (size > n->size && (n->arg & GROW)) ||
                               (!data && size < n->size && (n->arg & SHRINK)));
}

static bool written(struct inode *n)
{
    MAPPED_EACH(r, n)
        if ((r->flags & R_SHARED) && !(r->flags & R_RDONLY))
            return true;
    return false;
}

// F_ADD_SEALS and F_GET_SEALS.
long memfd_seals(struct file *f, bool add, unsigned seals)
{
    struct inode *n = f->entry ? f->entry->node : NULL;
    if (!n || n->sb != &files)
        return -EINVAL;
    if (!add)
        return n->arg;
    if (seals & ~31u)
        return -EINVAL;
    if (!(f->flags & 3) || (n->arg & SEAL))
        return -EPERM;
    if ((seals & WRITE) && written(n))
        return -EBUSY;
    n->arg |= seals;
    return 0;
}

static void wipe(struct inode *n, size_t lo, size_t hi)
{
    if (lo < hi && chunk_present(n, lo))
        memset(chunk_fill(n, lo), 0, hi - lo);
}

// The modes of Linux tmpfs: 0, KEEP_SIZE, and PUNCH_HOLE with KEEP_SIZE.
// Nothing can be held beyond the end, so KEEP_SIZE fills up to there only.
int memory_fallocate(struct inode *n, unsigned mode, size_t pos, size_t len)
{
    size_t end = pos + len, old = n->size;
    if ((long)pos < 0 || (long)len <= 0)
        return -EINVAL;
    if (mode > 1 && mode != 3)
        return -EOPNOTSUPP;
    if (region_text(n, false))
        return -ETXTBSY;
    if ((long)end < 0)
        return -EFBIG;
    if (mode == 3) {
        if (n->pinned || (n->sb == &files && (n->arg & (WRITE | FUTURE))))
            return -EPERM;
        end = end < old ? end : old;
        if (pos >= end)
            return 0;
        size_t lo = (pos + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1),
               hi = end == old ? (end + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1) : end & ~(PAGE_SIZE - 1);
        wipe(n, pos, lo < end ? lo : end);
        if (lo < hi)
            chunk_punch(n, lo, hi);
        if (hi >= lo)
            wipe(n, hi, end);
        stamp(n, MODIFY | CHANGE);
        return 0;
    }
    if (!mode && end > old) {
        if (memfd_refuses(n, end, false))
            return -EPERM;
        int err = resize(n, end);
        if (err)
            return err;
    }
    end = end < n->size ? end : n->size;
    for (size_t at = pos & ~(PAGE_SIZE - 1); at < end; at += PAGE_SIZE)
        if (!frame_spare() || !chunk_fill(n, at)) {
            if (n->size != old)
                resize(n, old);
            return -ENOSPC;
        }
    stamp(n, CHANGE);
    return 0;
}
