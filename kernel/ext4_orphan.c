// Deleted inodes that are still open. ext_orphan lists one on disk, ext_release
// queues it at its last use, ext_reap frees it from a caller that may sleep and
// ext_adopt finishes at mount what a crash interrupted. ext_shorten frees the
// blocks of files that do not fit into one transaction; they are listed too.
#include "journal.h"
#include <kernel/boot.h>
#include <kernel/xattr.h>

unsigned ext_orphans;

// With a journal, open but deleted inodes form a list on disk that a mount
// after a crash works through: the superblock names the first, each inode's
// deletion time the next. e2fsck reads the same list.
static int orphan_link(unsigned ino, unsigned next)
{
    byte *p = ino ? ext_raw(ino) : block_hold(0, false);
    if (!p)
        return -EIO;
    put32(p + (ino ? 20 : 1024 + 232), next);
    block_log(p);
    return 0;
}

static int orphan_next(unsigned ino, unsigned *next)
{
    byte *p = ino ? ext_raw(ino) : block_hold(0, false);
    if (!p)
        return -EIO;
    *next = word(p + (ino ? 20 : 1024 + 232));
    block_put(p, false);
    return 0;
}

static int enlist(struct inode *n)
{
    unsigned first;
    if (!journal.active)
        return 0;
    int err = orphan_next(0, &first);
    if (!err)
        err = orphan_link(n->ino, first);
    return err ? err : orphan_link(0, n->ino);
}

int ext_orphan(struct inode *n)
{
    n->ext->deleted = true;
    ext_orphans++;
    return enlist(n);
}

int ext_mark(struct inode *n)
{
    return n->ext->deleted ? 0 : enlist(n);
}

static int unorphan(unsigned ino)
{
    unsigned at = 0, next, after;
    if (!journal.active)
        return 0;
    for (unsigned hops = 0; hops <= inodes; hops++) {
        int err = orphan_next(at, &next);
        if (err || !next || next > inodes)
            return err ? err : -EIO;
        if (next == ino) {
            err = orphan_next(ino, &after);
            return err ? err : orphan_link(at, after);
        }
        at = next;
    }
    return -EIO;
}

// Last put can run on the scheduler stack during fatal signal delivery.
// Keep deleted inodes until a VFS caller can sleep to reclaim them.
struct ext_inode *ext_dead;

static void destroy(struct inode *n)
{
    kfree(n->ext);
    extra_free(n);
    kfree(n);
}

void ext_release(struct inode *n)
{
    ext_leave(n->ext);
    if (!n->ext->deleted)
        return destroy(n);
    n->ext->next = ext_dead;
    ext_dead = n->ext;
}

// Free the blocks of a listed file from there on, in as many transactions as
// it takes. A file that stays leaves the list with the last one.
static int shorten(struct inode *n, size_t keep, bool stays)
{
    int err;
    do {
        cache_throttle();
        if ((err = journal_start()))
            return err;
        err = ext_trim(n, keep);
        if (!err && stays)
            err = unorphan(n->ino);
        int saved = ext_writable ? ext_store(n) : -EIO;
        if (saved)
            err = saved;
        journal_stop(err, &(bool){true});
    } while (err == 1);
    return err;
}

int ext_shorten(struct inode *n, size_t keep)
{
    return shorten(n, keep, !n->ext->deleted);
}

static int reclaim(struct inode *n)
{
    int err = shorten(n, 0, false);
    if (err || (err = journal_start()))
        return err;
    err = ext_attrs_free(n->ino);
    if (!err)
        err = unorphan(n->ino);
    byte *raw = err ? NULL : ext_raw(n->ino);
    if (raw) {
        memset(raw, 0, inode_size);
        block_log(raw);
        err = ext_free(true, (n->mode & 0170000) == DIR, n->ino, 1);
    } else if (!err)
        err = -EIO;
    journal_stop(err, &(bool){true});
    return err;
}

void ext_reap(void)
{
    while (ext_dead) {
        struct inode *n = ext_dead->node;
        ext_dead = ext_dead->next;
        // An abort leaves reclaiming to e2fsck or the next mount.
        int err = journal.aborted ? 0 : reclaim(n);
        if (err)
            klog(KERN_ERR, "ext4 orphan inode=%u error=%d", (unsigned)n->ino, err);
        else
            ext_orphans--;
        destroy(n);
    }
}

// Finish what a crash interrupted: free deleted inodes, cut others to size.
int ext_adopt(void)
{
    unsigned ino, count = 0;
    int err;
    while (!(err = orphan_next(0, &ino)) && ino && count++ < inodes) {
        struct inode *known = ext_known(ino), *n = known ? known : kmalloc(sizeof *n);
        if (!n)
            return -ENOMEM;
        if (!known) {
            *n = (struct inode){0};
            err = ext_inode(n, ino);
        }
        if (!err)
            err = n->links || known ? shorten(n, (n->size + PAGE_SIZE - 1) / PAGE_SIZE, true) : reclaim(n);
        if (!known) {
            if (n->ext)
                ext_drop(n);
            extra_free(n);
            kfree(n);
        }
        if (err)
            return err;
    }
    if (count)
        klog(KERN_INFO, "ext4 orphans cleaned count=%u", count);
    return err;
}
