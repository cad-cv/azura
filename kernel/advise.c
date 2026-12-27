// madvise, mincore and the mlock family. All of them only look at regions
// and leaves. Calls that wait for pages are replayed until nothing is missing.
#include <kernel/sysno.h>
#include <kernel/disk.h>
#include <kernel/smp.h>
#include <kernel/swap.h>
#include <kernel/ksm.h>

#define MASK (PAGE_SIZE - 1)

enum {
    NORMAL_ACCESS,
    RANDOM_ACCESS,
    SEQUENTIAL,
    WILLNEED,
    DONTNEED,
    FREE = 8,
    REMOVE,
    DONTFORK,
    DOFORK,
    MERGEABLE,
    UNMERGEABLE,
    HUGEPAGE,
    NOHUGEPAGE,
    DONTDUMP = 16,
    DODUMP,
    WIPEONFORK,
    KEEPONFORK,
    COLD,
    PAGEOUT,
    POPULATE_READ,
    POPULATE_WRITE,
    DONTNEED_LOCKED
};

static bool known(unsigned advice)
{
    // COLLAPSE may fail at any time, so it always does.
    return advice <= DONTNEED || (advice >= FREE && advice <= DONTNEED_LOCKED);
}

// Start reading the file behind a range without waiting for it.
static void readahead(struct region *r, uintptr_t lo, uintptr_t hi)
{
    struct inode *n = r->file ? r->file->node : NULL;
    if (!n || !n->ext)
        return;
    for (uintptr_t va = lo; va < hi && !disk_full(); va += DISK_SEGMENTS * PAGE_SIZE) {
        size_t pos = r->offset + (va - r->start);
        if (pos >= n->size || ext_prefetch(n, pos))
            break;
    }
}

// Free the blocks of a shared tmpfs range. ext4 cannot punch holes.
static int punch(struct region *r, uintptr_t lo, uintptr_t hi)
{
    struct inode *n = r->file ? r->file->node : NULL;
    if (!(r->flags & R_SHARED) || !n || (r->flags & R_LOCKED))
        return -EINVAL;
    if (r->flags & R_RDONLY)
        return -EACCES;
    if (n->ext || (r->flags & R_FIXED) || n->pinned)
        return -EOPNOTSUPP;
    chunk_punch(n, r->offset + (lo - r->start), r->offset + (hi - r->start));
    return 0;
}

static int advise_region(struct task *t, struct region *r, uintptr_t lo, uintptr_t hi, unsigned advice)
{
    struct space *s = &t->proc->mm->space;
    bool plain = !r->file && !(r->flags & R_SHARED);
    switch (advice) {
    case FREE:
        if (!plain)
            return -EINVAL;
        // Fall through. Freed at once instead of under memory pressure.
    case DONTNEED: case DONTNEED_LOCKED:
        // Programs loaded as a private copy cannot be read again.
        if (((r->flags & R_LOCKED) && advice != DONTNEED_LOCKED) || r->kind == IMAGE || (r->flags & R_FIXED))
            return -EINVAL;
        cpu_quiesce_range(s->root, lo, hi);
        user_zap(s, lo, hi, false);
        return 0;
    case COLD: case PAGEOUT:
        // File pages stay in the cache. Private ones need swap.
        if (r->flags & R_LOCKED)
            return -EINVAL;
        if (advice == PAGEOUT && r->file && r->file->node->ext) {
            cpu_quiesce_range(s->root, lo, hi);
            user_zap(s, lo, hi, true);
        }
        return advice == PAGEOUT && !(r->flags & (R_SHARED | R_FIXED)) && !swap_range(t, s, lo, hi) ? REPLAY : 0;
    case WILLNEED: readahead(r, lo, hi); return 0;
    case REMOVE: return punch(r, lo, hi);
    case MERGEABLE:
        return !plain || region_flag(s, lo, hi, R_MERGE, 0) ? 0 : -EAGAIN;
    case UNMERGEABLE:
        if (!(r->flags & R_MERGE))
            return 0;
        return ksm_split(s, lo, hi) && region_flag(s, lo, hi, 0, R_MERGE) ? 0 : -EAGAIN;
    case HUGEPAGE: case NOHUGEPAGE:
        // Existing pages stay as they are, only later faults differ.
        return region_flag(s, lo, hi, advice == HUGEPAGE ? R_HUGE : R_NOHUGE,
                           advice == HUGEPAGE ? R_NOHUGE : R_HUGE) ? 0 : -EAGAIN;
    case WIPEONFORK:
        if (!plain)
            return -EINVAL;
        // Fall through.
    case DONTFORK: case DOFORK: case KEEPONFORK: case DONTDUMP: case DODUMP: {
        unsigned flag = advice <= DOFORK ? R_NOFORK : advice <= DODUMP ? R_NODUMP : R_WIPE;
        bool on = advice == DONTFORK || advice == DONTDUMP || advice == WIPEONFORK;
        return region_flag(s, lo, hi, on ? flag : 0, on ? 0 : flag) ? 0 : -EAGAIN;
    }
    default: return 0; // access patterns are hints for a reader this simple
    }
}

static int populate(struct task *t, uintptr_t addr, uintptr_t end, unsigned need)
{
    struct space *s = &t->proc->mm->space;
    for (; addr < end; addr += PAGE_SIZE)
        while (!(user_allows(s, addr) & need)) {
            int err = fault_resolve(t, addr, need);
            if (err)
                return err;
        }
    return 0;
}

static long advise(struct task *t, uintptr_t addr, size_t len, unsigned advice)
{
    struct space *s = &t->proc->mm->space;
    if (!known(advice) || (addr & MASK) || len > USER_TOP)
        return -EINVAL;
    len = (len + MASK) & ~MASK;
    if (addr + len > USER_TOP)
        return -ENOMEM;
    uintptr_t end = addr + len;
    if (advice == POPULATE_READ || advice == POPULATE_WRITE) {
        if (!region_covers(s, addr, end))
            return -ENOMEM;
        int err = populate(t, addr, end, advice == POPULATE_READ ? 1 : 2);
        return err == FAULT_BLOCKED  ? REPLAY
               : err == FAULT_ACCESS ? -EINVAL
               : err == FAULT_MAP    ? -ENOMEM
               : err                 ? -EFAULT
                                     : 0;
    }
    // Linux applies the advice around holes and reports them at the end.
    long result = 0;
    while (addr < end) {
        struct region *r = region_after(s->root, addr);
        if (!r || r->start >= end)
            return -ENOMEM;
        if (r->start > addr) {
            result = -ENOMEM;
            addr = r->start;
        }
        uintptr_t hi = r->end < end ? r->end : end;
        int err = advise_region(t, r, addr, hi, advice);
        if (err)
            return err;
        addr = hi;
    }
    return result;
}

// Whether a page could be used without I/O, for files even if not mapped.
static bool resident(struct space *s, struct region *r, uintptr_t va)
{
    if (user_allows(s, va) & 8)
        return true;
    size_t pos = r->offset + (va - r->start);
    struct inode *n = r->file ? r->file->node : NULL;
    if (!n || (r->flags & R_FIXED) || pos >= n->size)
        return false;
    return n->ext ? ext_cached(n, pos) : chunk_present(n, pos);
}

static long core(struct space *s, uintptr_t addr, size_t len, uintptr_t out)
{
    unsigned char state[256];
    if (addr & MASK)
        return -EINVAL;
    if (len > USER_TOP || addr > USER_TOP - len)
        return -ENOMEM;
    size_t pages = (len + MASK) / PAGE_SIZE;
    if (!region_covers(s, addr, addr + pages * PAGE_SIZE))
        return -ENOMEM;
    for (size_t i = 0; i < pages;) {
        size_t n = 0;
        for (; n < sizeof state && i + n < pages; n++) {
            uintptr_t va = addr + (i + n) * PAGE_SIZE;
            state[n] = resident(s, region_find(s->root, va), va);
        }
        if (copy_to_user(s, out + i, state, n))
            return -EFAULT;
        i += n;
    }
    return 0;
}

long advise_call(struct task *t, uint64_t *a)
{
    return a[8] == SYS_mincore ? core(&t->proc->mm->space, a[0], a[1], a[2]) : advise(t, a[0], a[1], a[2]);
}

static size_t locked(struct space *s)
{
    size_t sum = 0;
    for (struct region *r = *regions_of(s->root); r; r = r->next)
        if (r->root == s->root && (r->flags & R_LOCKED))
            sum += r->end - r->start;
    return sum;
}

static long lock_range(struct task *t, uintptr_t addr, size_t len, bool wait)
{
    struct space *s = &t->proc->mm->space;
    len = (len + (addr & MASK) + MASK) & ~MASK;
    addr &= ~MASK;
    if (len > USER_TOP || addr > USER_TOP - len)
        return -EINVAL;
    if (!region_covers(s, addr, addr + len))
        return -ENOMEM;
    if (locked(s) + len > rlimit(t->proc, LIMIT_MEMLOCK) && !capable(t, CAP_IPC_LOCK))
        return -ENOMEM;
    if (!region_flag(s, addr, addr + len, R_LOCKED, 0))
        return -ENOMEM;
    for (uintptr_t end = addr + len; wait && addr < end;) {
        struct region *r = region_find(s->root, addr);
        uintptr_t hi = r->end < end ? r->end : end;
        if (!(r->prot & 7))
            return -ENOMEM;
        int err = populate(t, addr, hi, (r->prot & 2) && !(r->flags & R_SHARED) ? 2 : r->prot & 3 ? 1 : 4);
        if (err)
            return err == FAULT_BLOCKED ? REPLAY : -ENOMEM;
        addr = hi;
    }
    return 0;
}

long lock_memory(struct task *t, uint64_t *a)
{
    struct image *im = t->proc->mm;
    struct space *s = &im->space;
    switch (a[8]) {
    case SYS_mlock2:
        if (a[2] & ~1UL)
            return -EINVAL;
        // Fall through.
    case SYS_mlock: return lock_range(t, a[0], a[1], a[8] == SYS_mlock || !a[2]);
    case SYS_munlock: {
        uintptr_t lo = a[0] & ~MASK;
        size_t len = (a[1] + (a[0] & MASK) + MASK) & ~MASK;
        if (len > USER_TOP || lo > USER_TOP - len)
            return -EINVAL;
        if (!region_covers(s, lo, lo + len))
            return -ENOMEM;
        return region_flag(s, lo, lo + len, 0, R_LOCKED) ? 0 : -ENOMEM;
    }
    case SYS_mlockall: {
        // MCL_CURRENT, MCL_FUTURE, MCL_ONFAULT
        if (!a[0] || (a[0] & ~7UL) || a[0] == 4)
            return -EINVAL;
        if (a[0] & 1) {
            size_t total = 0;
            for (struct region *r = *regions_of(s->root); r; r = r->next)
                if (r->root == s->root)
                    total += r->end - r->start;
            if (total > rlimit(t->proc, LIMIT_MEMLOCK) && !capable(t, CAP_IPC_LOCK))
                return -ENOMEM;
            for (struct region *r = *regions_of(s->root); r; r = r->next)
                if (r->root == s->root)
                    r->flags |= R_LOCKED;
            for (struct region *r = region_after(s->root, 0); r; r = region_after(s->root, r->end)) {
                if (!(r->prot & 7) || (a[0] & 4))
                    continue;
                unsigned need = (r->prot & 2) && !(r->flags & R_SHARED) ? 2 : r->prot & 3 ? 1 : 4;
                if (populate(t, r->start, r->end, need) == FAULT_BLOCKED)
                    return REPLAY;
            }
        }
        im->lock_future = a[0] & 2 ? R_LOCKED : 0;
        return 0;
    }
    default:
        for (struct region *r = *regions_of(s->root); r; r = r->next)
            if (r->root == s->root)
                r->flags &= ~R_LOCKED;
        im->lock_future = 0;
        return 0;
    }
}
