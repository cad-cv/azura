// ext4 pages for page faults. ext_map fills one leaf and the cached ones
// around it without the disk mutex, ext_load reads one with it.
#include "cache.h"
#include <kernel/fast.h>
#include <kernel/smp.h>

#define AROUND 64 // pages of file text or data mapped by one fault
#define READ_ALIGN 16

// Resident and usable now, without waiting.
static struct buffer *ready(size_t block)
{
    struct buffer *b = buffer_find(block);
    return b && b->io != READING && !b->failed ? b : NULL;
}

// ext_find for a sharer of the kernel lock knows only what is resident.
static int find(struct inode *n, size_t page, struct extent *e, struct task *t)
{
    if (cpu_exclusive())
        return ext_find(n, page, e, t, false);
    return extent_fast(n, page, e) ? 0 : -EAGAIN;
}

// Beyond the end of the file a mapping shows zeroes. Another sharer may map the
// page or make the file longer right now, so only the lock holder clears it.
static bool tail_clear(char *page, size_t from)
{
    while (from % 8 && !page[from])
        from++;
    if (from % 8)
        return false;
    while (from < PAGE_SIZE && !*(uint64_t *)(page + from))
        from += 8;
    return from == PAGE_SIZE;
}

// Map what the cache already holds around va. Costs far less than the faults
// it saves. Never fills the last frames the cache could still evict.
static void around(struct space *s, struct region *r, uintptr_t va, struct extent e)
{
    uintptr_t lo = va & ~(AROUND * PAGE_SIZE - 1), hi = lo + AROUND * PAGE_SIZE, frames[AROUND];
    if (lo < r->start)
        lo = r->start;
    if (hi > r->end)
        hi = r->end;
    // The page that holds the end of the file needs its tail cleared first.
    size_t first = (r->offset + (lo - r->start)) / PAGE_SIZE, whole = r->file->node->size / PAGE_SIZE;
    unsigned count = (hi - lo) / PAGE_SIZE, i = (va - lo) / PAGE_SIZE;
    if (first >= whole || !cache_room(AROUND + 16))
        return;
    if (count > whole - first)
        count = whole - first;
    // Turn the extent of va into the one of the first page, if it covers that.
    if (i <= e.before)
        e = (struct extent){e.block - i, 0, e.run + i};
    else
        e.run = 0;
    for (i = 0; i < count; i++, e.block++, e.run--) {
        if (!e.run && find(r->file->node, first + i, &e, NULL))
            break;
        struct buffer *b = e.block ? ready(e.block) : NULL;
        frames[i] = b ? physical(b->page) : 0;
        if (b && (r->prot & 4) && !b->coded)
            cache_code(frames[i]);
        if (!e.block) // a hole, look again at the next page
            e = (struct extent){-1UL, 0, 1};
    }
    user_map_near(s, lo, frames, i, r->prot, OF_FILE | (r->flags & R_SHARED ? IS_SHARED | HELD_BACK : 0));
}

// Unmap file pages until the cache can evict something again. Several
// mappings can share a frame, so dropping a few leaves may not be enough.
bool ext_room(void)
{
    while (!cache_room(16))
        if (!region_unpin(1024))
            return false;
    return true;
}

int ext_map(struct space *s, struct region *r, uintptr_t va, unsigned need, struct task *t)
{
    struct inode *n = r->file->node;
    size_t pos = r->offset + (va - r->start);
    bool shared = r->flags & R_SHARED, copy = !shared && (need & 2);
    if (ext_busy == n) {
        if (t)
            disk_wait(t);
        return FAULT_BLOCKED;
    }
    struct extent e;
    bool sharer = !cpu_exclusive();
    int err = find(n, pos / PAGE_SIZE, &e, t);
    if (err)
        return err == -EAGAIN || err == -ENOMEM ? err : FAULT_BUS;
    // No sharer dirties a page or looks at a hole, see memory_map.
    if (sharer && (!e.block || (shared && (need & 2)) || !cache_room(16)))
        return FAULT_BLOCKED;
    if (!e.block) {
        if (shared && (need & 2))
            return ext_writable ? FAULT_DISK : FAULT_BUS;
        uintptr_t pa = physical(zero_page);
        unsigned how = OF_FILE | (shared ? IS_SHARED | HELD_BACK : 0);
        if (copy) {
            if (!(pa = frame_alloc()))
                return FAULT_OOM;
            page_zero(direct(pa));
            how = 0;
        }
        if (user_map(s, va, pa, r->prot, how))
            return 0;
        if (copy)
            free_pages(pa, 1);
        return FAULT_OOM;
    }
    struct buffer *b = ready(e.block);
    if (!b) {
        if (!t)
            return FAULT_BLOCKED;
        // Read from an aligned block, so that text used backwards comes along.
        size_t back = pos / PAGE_SIZE % READ_ALIGN, first = e.block;
        if (back <= e.before && !buffer_find(e.block - back))
            first -= back;
        unsigned more = e.block - first + e.run - 1;
        err = buffer_get(t, first, &b, false, more < DISK_SEGMENTS ? more : DISK_SEGMENTS - 1);
        // An error belongs to the block asked for, not to an earlier neighbor.
        if (err == -EIO && first != e.block)
            err = buffer_get(t, e.block, &b, false, 0);
        if (err)
            return err == -EIO ? FAULT_BUS : err;
        if (!(b = ready(e.block)))
            return FAULT_BLOCKED;
    }
    uintptr_t pa = physical(b->page);
    if (!sharer)
        buffer_touch(b);
    else if (!cache_peek(e.block) || (n->size - pos < PAGE_SIZE && !tail_clear(b->page, n->size - pos)))
        return FAULT_BLOCKED;
    if (!sharer && n->size - pos < PAGE_SIZE && page_refs(pa) == 1)
        memset(b->page + n->size - pos, 0, PAGE_SIZE - (n->size - pos));
    // Keep some frames evictable. Unmap other text, then settle for a copy.
    if (!copy && !cache_room(16)) {
        if (!t || !ext_room()) {
            // What is left is locked or on its way to or from the disk.
            if (shared)
                return !t || cache_clean(t) ? FAULT_BLOCKED : FAULT_BUS;
            copy = true;
        }
    }
    page_get(pa); // the allocator below may evict idle blocks
    unsigned how = OF_FILE;
    if (copy) {
        uintptr_t own = frame_alloc();
        if (own)
            page_copy(direct(own), direct(pa));
        free_pages(pa, 1);
        if (!(pa = own))
            return FAULT_OOM;
        if (r->prot & 4)
            clean_code(pa);
        how = 0;
    } else {
        if (shared) {
            how |= IS_SHARED | (need & 2 ? 0 : HELD_BACK);
            if (need & 2) {
                if (!ext_writable) {
                    free_pages(pa, 1);
                    return FAULT_BUS;
                }
                page_refs(pa); // no spare references from now on, see kernel/stash.h
                b->mapped = true;
                buffer_mark(b);
            }
        }
        if (r->prot & 4)
            cache_code(pa);
    }
    if (!user_map(s, va, pa, r->prot, how)) {
        free_pages(pa, 1);
        return FAULT_OOM;
    }
    if (how & OF_FILE)
        around(s, r, va, e);
    return 0;
}

// Later stores to a mapped frame bypass the cache.
void ext_dirty(uintptr_t pa)
{
    struct buffer *b = frame_owner(direct(pa));
    if (b) {
        page_refs(pa); // settles, see ext_map
        b->mapped = true;
        buffer_mark(b);
    }
}

// Bring one page of the file into the cache, parking as long as it takes.
int ext_load(struct inode *n, size_t pos)
{
    size_t block;
    char byte;
    if (ext_busy == n)
        return -EAGAIN; // the caller is changing this very file
    if (ext_block(n, pos / PAGE_SIZE, &block))
        return -EIO;
    return block ? block_copy(block, 0, &byte, 1, DISK_SEGMENTS - 1) : 0;
}

bool ext_cached(struct inode *n, size_t pos)
{
    struct extent e;
    return ext_busy != n && !ext_find(n, pos / PAGE_SIZE, &e, NULL, false) && e.block && ready(e.block);
}

// Queue one read for this position unless its block is there already. Fails
// if that is not possible right now.
int ext_prefetch(struct inode *n, size_t pos)
{
    struct extent e;
    if (ext_busy == n || ext_find(n, pos / PAGE_SIZE, &e, NULL, false))
        return -EAGAIN;
    size_t left = (n->size - pos + PAGE_SIZE - 1) / PAGE_SIZE;
    if (left > e.run)
        left = e.run;
    if (left > DISK_SEGMENTS)
        left = DISK_SEGMENTS;
    return !e.block || buffer_find(e.block) ? 0 : cache_prefetch(e.block, left);
}
