// mmap, munmap, brk, mprotect and madvise under a share of the kernel lock, for
// calls[] in kernel/share.c. Each holds the lock of the space around the ordinary
// code in kernel/vm.c or kernel/advise.c, once nothing in the way is left.
#include <kernel/sysno.h>
#include <kernel/disk.h>
#include <kernel/fast.h>
#include <kernel/share.h>

#define ANON 0x20
#define SLOW 0xa000 // MAP_LOCKED and MAP_POPULATE, which fill pages later

// Too little memory is the one failure that the holder of the kernel lock can
// do something about. Regions may be split by then, which nobody can tell.
static enum share finish(struct frame *f, struct space *s, long result)
{
    space_unlock(s);
    if (result == -ENOMEM)
        return SHARE_LEAVE;
    f->x[0] = result;
    return SHARE_DONE;
}

// Files whose mapping only needs their dentry. Only a process with one thread:
// nobody can close the descriptor meanwhile.
static bool file_plain(struct task *t, uint64_t fd)
{
    struct file *f = t->proc->refs == 1 ? getfile(t, fd) : NULL;
    if (!f || f->uring || !f->entry || TYPE(f->entry) != REG || f->entry->node->device)
        return false;
    struct inode *n = f->entry->node;
    return n->sb && (n->sb->kind == TMPFS ||
                     (n->ext && !access_due(f->entry, f->flags, (realtime_offset() + monotonic_ns()) / 1000000000)));
}

enum share share_map(struct task *t, struct frame *f)
{
    struct image *im = t->proc->mm;
    struct space *s = &im->space;
    uint64_t *a = f->x, len = (a[1] + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    bool shared = (a[3] & 3) != 2;
    // A new mapping of a file could slip in while swapon waits for the disk.
    if (!s->root || im->lock_future || (a[3] & SLOW) || a[1] > USER_TOP || !space_plain() ||
        (!(a[3] & ANON) && disk_owner) || (a[3] & ANON ? shared : !file_plain(t, a[4])))
        return SHARE_LEAVE;
    space_lock(s);
    // A range in use gets replaced. vm_call finds out whether it is a good one.
    if ((a[3] & 0x10) && !region_vacant(s->root, a[0], a[0] + len) && !mm_unused(t, a[0], a[0] + len, 0))
        return finish(f, s, -ENOMEM);
    return finish(f, s, vm_call(t, a));
}

// munmap and mprotect.
enum share share_edit(struct task *t, struct frame *f)
{
    struct space *s = &t->proc->mm->space;
    uint64_t *a = f->x, len = (a[1] + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (!s->root || a[1] > USER_TOP || !space_plain())
        return SHARE_LEAVE;
    space_lock(s);
    if (!mm_unused(t, a[0], a[0] + len, a[8] == SYS_mprotect ? a[2] : 0))
        return finish(f, s, -ENOMEM);
    return finish(f, s, vm_call(t, a));
}

enum share share_break(struct task *t, struct frame *f)
{
    struct image *im = t->proc->mm;
    struct space *s = &im->space;
    uint64_t *a = f->x, want = a[0];
    if (!s->root || im->lock_future || !space_plain())
        return SHARE_LEAVE;
    space_lock(s);
    bool change = want >= im->heap_start && want < USER_TOP;
    if (change && want < im->brk && !mm_unused(t, want, (im->brk + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1), 0))
        return finish(f, s, -ENOMEM);
    long result = vm_call(t, a);
    return finish(f, s, change && (uint64_t)result != want ? -ENOMEM : result);
}

// Advice that empties leaves or sets flags of regions.
enum share share_advise(struct task *t, struct frame *f)
{
    struct space *s = &t->proc->mm->space;
    const uint64_t sure = 7 | 1 << 4 | 1 << 8 | 3 << 10 | 63 << 14; // see kernel/advise.c
    if (!s->root || f->x[2] > 19 || !(sure >> f->x[2] & 1) || !space_plain())
        return SHARE_LEAVE;
    space_lock(s);
    long result = advise_call(t, f->x);
    return finish(f, s, result == -EAGAIN ? -ENOMEM : result);
}
