// mremap: shrink, grow in place, move, duplicate a shared mapping and leave
// an emptied source behind with MREMAP_DONTUNMAP. Pages move, never copy.
#include <kernel/disk.h>
#include <kernel/smp.h>

#define MASK (PAGE_SIZE - 1)
enum { MAYMOVE = 1, FIXED = 2, DONTUNMAP = 4 };

static bool overlap(uintptr_t a, size_t alen, uintptr_t b, size_t blen)
{
    return a < b + blen && b < a + alen;
}

static long move(struct task *t, struct region r, uintptr_t from, size_t old, uintptr_t to, size_t size, bool keep)
{
    struct space *s = &t->proc->mm->space;
    uintptr_t source = r.start;
    r.offset += from - source;
    r.uffd = NULL; // a moved range is not watched any more
    r.flags &= ~(R_MISSING | R_GUARD);
    r.start = to;
    r.kind = r.kind == HEAP ? MAPPING : r.kind;
    r.end = to + size;
    size_t len = old < size ? old : size;
    if (!region_map(s, &r))
        return -ENOMEM;
    if (len) {
        cpu_quiesce(s->root);
        if (!user_move(s, from, to, len)) {
            region_unmap(s, to, to + size);
            return -ENOMEM;
        }
        mm_changed(s->root, from, from + old, 0);
    }
    if (len && !keep && !region_unmap(s, from, from + old)) {
        // No memory to split the source region. Put the pages back.
        user_move(s, to, from, len);
        region_unmap(s, to, to + size);
        return -ENOMEM;
    }
    if (len && keep)
        region_flag(s, from, from + old, 0, R_LOCKED);
    if ((r.flags & R_LOCKED) && size > old)
        t->populate = (struct range){to + old, to + size};
    return to;
}

long remap_call(struct task *t, uint64_t *a)
{
    struct space *s = &t->proc->mm->space;
    uintptr_t addr = a[0], to = a[4];
    unsigned flags = a[3];
    if ((flags & ~7u) || (addr & MASK) || a[1] > USER_TOP)
        return -EINVAL;
    if (a[2] > USER_TOP)
        return -ENOMEM;
    size_t old = (a[1] + MASK) & ~MASK, size = (a[2] + MASK) & ~MASK;
    if (!size || ((flags & (FIXED | DONTUNMAP)) && !(flags & MAYMOVE)) || ((flags & DONTUNMAP) && old != size))
        return -EINVAL;
    if (flags & FIXED) {
        if ((to & MASK) || !to || to > USER_TOP - size || overlap(addr, old, to, size))
            return -EINVAL;
    }
    struct region *r = region_find(s->root, addr);
    if (!r || old > r->end - addr || r->kind == IMAGE || r->kind == STACK)
        return -EFAULT;
    if (!old && (!(r->flags & R_SHARED) || !(flags & MAYMOVE)))
        return -EINVAL;
    if ((r->flags & R_FIXED) && (size > old || (flags & DONTUNMAP)))
        return -EFAULT;
    if (r->file && r->offset + (addr - r->start) > INT64_MAX - size)
        return -EINVAL;
    if (size > old && size - old > ram_size && !(r->flags & R_NORESERVE) && (r->prot & 2))
        return -ENOMEM;
    if (!(flags & (FIXED | DONTUNMAP)) && old) {
        if (size <= old)
            return region_unmap(s, addr + size, addr + old) ? (long)addr : -ENOMEM;
        if (addr + old == r->end && size <= USER_TOP - addr && region_vacant(s->root, r->end, addr + size)) {
            struct region more = *r;
            more.offset += r->end - r->start;
            more.start = r->end;
            more.end = addr + size;
            if (limit_memory(t, more.start, more.end, !(more.flags & R_SHARED) && !more.file && (more.prot & 2)))
                return -ENOMEM;
            if (!region_map(s, &more))
                return -ENOMEM;
            if (more.flags & R_LOCKED)
                t->populate = (struct range){addr + old, addr + size};
            return addr;
        }
        if (!(flags & MAYMOVE))
            return -ENOMEM;
    }
    struct region copy = *r;
    if (!(flags & FIXED) && !(to = vm_hole(s, flags & DONTUNMAP ? to : 0, size)))
        return -ENOMEM;
    if (limit_memory(t, to, to + size, !(copy.flags & R_SHARED) && !copy.file && (copy.prot & 2)))
        return -ENOMEM;
    // region_map may free the region that *r names, and its file reference.
    retain(copy.file);
    long result = move(t, copy, addr, old, to, size, flags & DONTUNMAP);
    release(copy.file);
    return result;
}
