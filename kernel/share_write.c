// write and pwrite64 of regular files on ext4 and tmpfs under a share of the
// kernel lock. One lock per inode orders the writers of a file. Data goes
// straight from user memory to the page of the file, in kernel/ext4_put.c and
// chunks_share.c, which refuse whatever is not simple.
#include <kernel/sysno.h>
#include <kernel/share_file.h>
#include <kernel/smp.h>
#include <kernel/xattr.h>
#include "ext4_share.h"

// Every page of it is there. Whoever holds the lock of the space keeps it so.
static bool probe(struct space *s, uintptr_t from, size_t len)
{
    char c;
    for (size_t at = 0; at < len; at += PAGE_SIZE - (from + at) % PAGE_SIZE)
        if (!user_fast(s, from + at, &c, 1, false))
            return false;
    return true;
}

enum share write_shared(struct task *t, struct frame *frame)
{
    uint64_t *a = frame->x;
    struct file *f = getfile(t, a[0]);
    size_t len = a[2], pos;
    bool seeks = a[8] == SYS_write, ok = false;
    if (!f || !f->entry || !len || len > (SHARE_PAGES - 1) * PAGE_SIZE || (f->flags & (PATH_ONLY | O_DIRECT)) ||
        !(f->flags & 3) || (f->flags & 3) == 3 || !share_files(t))
        return SHARE_LEAVE;
    struct inode *n = f->entry->node;
    if (!share_plain(n) || TYPE(f->entry) != REG || n->swap || (n->mode & 06000) || (n->extra && n->extra->cap_size) ||
        (!seeks && (long)a[3] < 0) || (seeks && !file_claim(f)))
        return SHARE_LEAVE;
    struct space *s = &t->proc->mm->space;
    inode_lock(n);
    pos = f->flags & APPEND ? n->size : seeks ? (size_t)f->pos : a[3];
    // A gap before pos has to be cleared.
    if (pos <= n->size && pos < t->proc->fsize_limit && len <= t->proc->fsize_limit - pos) {
        space_lock(s);
        ok = probe(s, a[1], len) &&
             (n->ext ? ext_write_shared(n, s, a[1], len, pos) : chunk_write_shared(n, s, a[1], len, pos));
        space_unlock(s);
    }
    inode_unlock(n);
    if (ok && seeks)
        f->pos = pos + len;
    if (seeks)
        file_unclaim(f);
    if (!ok)
        return SHARE_LEAVE;
    a[0] = len;
    return SHARE_DONE;
}
