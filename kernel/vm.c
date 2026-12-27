// vm_call manages mappings, protection, msync and a byte-granular break. It
// only edits regions, kernel/fault.c populates them. See kernel/advise.c and
// kernel/remap.c for the rest of the memory calls.
#include <kernel/sysno.h>
#include <kernel/disk.h>
#include <kernel/swap.h>
#include <kernel/driver.h>
#include <kernel/smp.h>
#include <kernel/uring.h>

#define MASK (PAGE_SIZE - 1)
#define FIXED 0x10
#define ANON 0x20
#define LOCKED 0x2000
#define NORESERVE 0x4000
#define POPULATE 0x8000
#define NOREPLACE 0x100000
#define PRIVATE 2
#define SHARED 1

static uintptr_t round_up(uintptr_t n)
{
    return (n + MASK) & ~MASK;
}

// Like Linux's default heuristic, refuse only what could never fit.
static bool absurd(size_t len, unsigned prot, unsigned flags)
{
    return len > ram_size + swap_total() * PAGE_SIZE && !(flags & R_NORESERVE) &&
           ((prot & 2) || (flags & R_SHARED));
}

static long set_break(struct task *t, uintptr_t addr)
{
    struct image *im = t->proc->mm;
    if (addr < im->heap_start || addr >= USER_TOP)
        return im->brk;
    struct space *s = &im->space;
    uintptr_t old = round_up(im->brk), end = round_up(addr);
    if (end > old) {
        struct region r = {.start = old, .end = end, .kind = HEAP, .prot = 3, .flags = im->lock_future};
        if (absurd(end - old, 3, 0) || !region_vacant(s->root, old, end) || limit_memory(t, old, end, true) ||
            !region_map(s, &r))
            return im->brk;
        if (im->lock_future)
            t->populate = (struct range){old, end};
    } else if (!region_unmap(s, end, old))
        return im->brk;
    return im->brk = addr;
}

// Stores through a shared mapping count as changes of the file by msync.
// Saving may sleep, so look for the next region again each time.
static void mark_stores(uintptr_t root, uintptr_t addr, uintptr_t end)
{
    for (struct region *r; (r = region_after(root, addr)) && r->start < end;) {
        struct dentry *file = r->file;
        struct resident u = {0};
        addr = r->end;
        if (file && file->node->ext && (r->flags & R_SHARED) && (r->prot & 2))
            u = user_resident(root, r->start, r->end);
        if (!(u.kinds[0][1] + u.kinds[1][1]))
            continue;
        retain(file);
        stamp(file->node, MODIFY | CHANGE);
        ext_save(file->node);
        release(file);
    }
}

// Lowest hole that fits, or 0. Regions are sorted, so skip whole ones.
uintptr_t vm_hole(struct space *s, uintptr_t hint, size_t len)
{
    hint &= ~MASK;
    if (hint && len <= USER_TOP && hint <= USER_TOP - len && region_vacant(s->root, hint, hint + len))
        return hint;
    uintptr_t addr = 1UL << 32;
    for (struct region *r = *regions_of(s->root); r && r->start < addr + len; r = r->next)
        if (r->root == s->root && addr < r->end)
            addr = r->end;
    return len <= USER_TOP && addr <= USER_TOP - len ? addr : 0;
}

static uintptr_t framebuffer(size_t offset) { return fb_base + offset; }

static long map(struct task *t, uint64_t *a, size_t len)
{
    struct image *im = t->proc->mm;
    struct space *s = &im->space;
    uintptr_t addr = a[0];
    unsigned prot = a[2], flags = a[3];
    bool shared = (flags & 3) == SHARED;
    if ((prot & ~7u) || !len || (!shared && (flags & 3) != PRIVATE && (flags & 15) != 3) || (a[5] & MASK))
        return -EINVAL;
    shared |= (flags & 15) == 3; // MAP_SHARED_VALIDATE
    struct region r = {.kind = MAPPING, .prot = prot,
                       .flags = im->lock_future | (shared ? R_SHARED : 0) | (flags & LOCKED ? R_LOCKED : 0) |
                                (flags & NORESERVE ? R_NORESERVE : 0)};
    struct dentry *memory = NULL;
    page_source *page = NULL;
    if (!(flags & ANON)) {
        struct file *f = getfile(t, a[4]);
        if (f && f->uring) {
            r.file = shared ? uring_map(f, &a[5]) : NULL;
            if (!r.file || len > round_up(r.file->node->size))
                return -EINVAL;
            goto place;
        }
        if (!f || (f->flags & PATH_ONLY))
            return -EBADF;
        if (f->entry && f->entry->node->device == RAMFB) {
            if (!shared || len > FB_SIZE || a[5] > FB_SIZE - len)
                return -EINVAL;
            page = framebuffer;
            r.flags |= R_FIXED;
        } else if (f->entry && f->entry->node->device == CDEV) {
            const struct cdev *d = cdev_of(f->entry->node);
            int err = !shared                  ? -EINVAL
                      : !d->map                ? -ENODEV
                      : a[5] > INT64_MAX - len ? -EOVERFLOW
                                               : d->map(f, &a[5], len);
            if (err)
                return err;
            page = d->page;
            r.flags |= R_FIXED;
        } else if (!f->entry || TYPE(f->entry) != REG || synthetic(f->entry->node))
            return -ENODEV;
        if (shared && (f->flags & 3) != 2)
            r.flags |= R_RDONLY;
        if ((r.flags & R_SHARED) && (f->flags & 3) == 2 && f->entry->node->sb->kind == SHMFS &&
            memfd_refuses(f->entry->node, 0, true)) {
            if (prot & 2)
                return -EPERM;
            r.flags |= R_RDONLY;
        }
        if ((f->flags & 1) || ((r.flags & R_RDONLY) && (prot & 2)))
            return -EACCES;
        if (a[5] > INT64_MAX - len)
            return -EOVERFLOW;
        r.file = f->entry;
        r.offset = a[5];
        r.flags |= R_NORESERVE & -(unsigned)shared; // the file provides the pages
    }
place:
    if (absurd(len, prot, r.flags & ~(r.file ? R_SHARED : 0)))
        return -ENOMEM;
    if (flags & (FIXED | NOREPLACE)) {
        if (addr & MASK)
            return -EINVAL;
        if (!addr)
            return -EPERM;
        if (addr > USER_TOP - len)
            return -ENOMEM;
        if ((flags & NOREPLACE) && !region_vacant(s->root, addr, addr + len))
            return -EEXIST;
    } else if (!(addr = vm_hole(s, addr, len)))
        return -ENOMEM;
    if (limit_memory(t, addr, addr + len, !shared && !r.file && (prot & 2)))
        return -ENOMEM;
    if ((im->mdwe & 1) && (prot & 6) == 6)
        return -EACCES;
    if (shared && !r.file && !(memory = r.file = shared_memory(len)))
        return -ENOMEM;
    r.start = addr;
    r.end = addr + len;
    bool ok = page ? region_fill(s, &r, page) : region_map(s, &r);
    release(memory);
    if (!ok)
        return -ENOMEM;
    if (!r.file && !shared && (prot & 6) == 2)
        fault_expect(s, &r);
    if ((flags & POPULATE) || (r.flags & R_LOCKED))
        t->populate = (struct range){addr, addr + len};
    // May sleep, everything is in place. A sharer saw before that nothing is due.
    if (r.file && r.file->node->ext && cpu_exclusive())
        accessed(r.file, getfile(t, a[4])->flags);
    return addr;
}

static long sync_range(struct task *t, struct space *s, uintptr_t addr, uintptr_t end, unsigned flags)
{
    if ((flags & ~7u) || (flags & 5) == 5)
        return -EINVAL;
    uintptr_t start = addr;
    if (!region_covers(s, addr, end))
        return -ENOMEM;
    if (flags & 2) // MS_INVALIDATE fails on locked memory
        for (struct region *r; addr < end; addr = r->end)
            if ((r = region_find(s->root, addr))->flags & R_LOCKED)
                return -EBUSY;
    if (!t->progress)
        mark_stores(s->root, start, end);
    return (flags & 4) ? cache_sync(t) : 0;
}

long vm_call(struct task *t, uint64_t *a)
{
    struct space *s = &t->proc->mm->space;
    uintptr_t addr = a[0], len = a[1];
    if (a[8] == SYS_brk)
        return set_break(t, addr);
    if (len > USER_TOP)
        return a[8] == SYS_munmap ? -EINVAL : -ENOMEM;
    if (a[8] == SYS_mmap)
        return map(t, a, round_up(len));
    if (addr & MASK)
        return -EINVAL;
    len = round_up(len);
    if (addr > USER_TOP - len)
        return a[8] == SYS_munmap ? -EINVAL : -ENOMEM;
    if (a[8] == SYS_msync)
        return sync_range(t, s, addr, addr + len, a[2]);
    if (a[8] == SYS_munmap)
        return !len ? -EINVAL : region_unmap(s, addr, addr + len) ? 0 : -ENOMEM;
    // mprotect. PROT_BTI and PROT_MTE need CPU features this kernel lacks.
    if (a[2] & ~7UL)
        return -EINVAL;
    if (mdwe_denies(t->proc->mm, addr, addr + len, a[2]))
        return -EACCES;
    return region_protect(s, addr, addr + len, a[2]);
}
