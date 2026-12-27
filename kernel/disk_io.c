// File and raw device transfers on top of the buffer cache, with adaptive
// readahead.
#include "cache.h"
#include <kernel/sysno.h>
#include <kernel/fast.h>
#include <kernel/smp.h>

// Blocks worth fetching with this one. Doubles while an inode is read in
// order, covers the rest of the request otherwise.
static unsigned ahead(struct inode *n, size_t logical, size_t left)
{
    size_t rest = (left - 1) / PAGE_SIZE;
    if (rest >= DISK_SEGMENTS)
        rest = DISK_SEGMENTS - 1;
    struct ext_inode *x = n->ext;
    if (!x)
        return rest;
    if (logical == x->expected) {
        x->window = x->window ? x->window * 2 : 7;
        if (x->window >= DISK_SEGMENTS)
            x->window = DISK_SEGMENTS - 1;
    } else if (logical + 1 != x->expected)
        x->window = 0;
    x->expected = logical + 1;
    return rest > x->window ? rest : x->window;
}

static long transfer_block(struct task *t, struct inode *n, uintptr_t addr, size_t len, bool write, long *offset,
                           bool partial)
{
    size_t pos = *offset;
    bool raw = n->device == VDA;
    if (raw && write && disk_mounted())
        return -EBUSY;
    if (!raw && write)
        return -EROFS;
    if (pos >= n->size)
        return write ? -ENOSPC : 0;
    size_t off = pos % PAGE_SIZE, block = pos / PAGE_SIZE, want = off + len;
    unsigned more = write ? 0 : ahead(n, block, want < n->size - pos + off ? want : n->size - pos + off);
    if (len > PAGE_SIZE - off)
        len = PAGE_SIZE - off;
    if (len > n->size - pos)
        len = n->size - pos;
    if (!raw && ext_block(n, block, &block))
        return -EIO;
    if (t->bad_buffer || disk_interrupted(t))
        return t->bad_buffer ? -EFAULT : -EINTR;
    static char zero[PAGE_SIZE], staging[PAGE_SIZE];
    struct space *s = &t->proc->mm->space;
    if (write) { // before the buffer, which a wait for user memory could lose
        int err = copy_from_user(s, staging, addr, len);
        if (err && copy_cold() && !fault_park(t, addr, len, 1))
            err = copy_from_user(s, staging, addr, len);
        if (err)
            return err;
    }
    char *data = zero;
    struct buffer *b = NULL;
    if (raw || block) {
        int err = buffer_get(partial ? NULL : t, block, &b, false, more);
        if (err)
            return err;
        data = b->page;
    }
    if (t->bad_buffer || disk_interrupted(t))
        return t->bad_buffer ? -EFAULT : -EINTR;
    if (write) {
        memcpy(data + off, staging, len);
        buffer_mark(b);
    } else {
        // A COW copyout may enter the allocator and reclaim clean buffers.
        if (b)
            page_get(physical(data));
        int err = copy_to_user(s, addr, data + off, len);
        if (err && copy_cold() && !fault_park(t, addr, len, 2))
            err = copy_to_user(s, addr, data + off, len);
        if (b)
            free_pages(physical(data), 1);
        if (err)
            return err;
    }
    *offset += len;
    return len;
}

// Scalar retries resume after completed blocks. Vector transfers can
// return a short count as soon as they reach the next block boundary.
long disk_io(struct task *t, struct inode *n, uintptr_t addr, size_t len, bool write, long *offset, bool partial)
{
    unsigned nr = t->saved->x[8];
    if (nr == SYS_readv || nr == SYS_writev)
        return transfer_block(t, n, addr, len, write, offset, partial);
    if (nr != SYS_read && nr != SYS_write && nr != SYS_pread64 && nr != SYS_pwrite64) {
        // preadv, preadv2 and io_uring. One segment of several. Park instead of replaying the call, since
        // progress cannot tell the segments apart.
        size_t done = 0;
        while (done < len) {
            long count = transfer_block(t, n, addr + done, len - done, write, offset, true);
            if (count <= 0)
                return done ? (long)done : count;
            done += count;
        }
        return done;
    }
    if (nr == SYS_pread64 || nr == SYS_pwrite64)
        *offset += t->progress;
    while (t->progress < len) {
        long count = transfer_block(t, n, addr + t->progress, len - t->progress, write, offset, false);
        if (count <= 0)
            return t->progress ? (long)t->progress : count;
        t->progress += count;
    }
    return t->progress;
}

// ext_find for resident tree nodes only. Anything odd is left to ext_find.
// Another sharer may be adding an entry to the root, so none of this counts
// before inode_seen, and nothing read here is trusted with an address.
bool extent_fast(struct inode *n, unsigned logical, struct extent *e)
{
    const unsigned char *p = n->ext->root;
    unsigned depth = half(p + 6), limit = 4;
    *e = (struct extent){0, 0, 1};
    if (depth > 5)
        return false;
    for (;; depth--, limit = 340) {
        unsigned count = half(p + 2);
        if (half(p) != 0xf30a || half(p + 6) != depth || count > half(p + 4) || half(p + 4) > limit)
            return false;
        while (count && word(p + count * 12) > logical)
            count--;
        if (!count)
            return true;
        p += count * 12;
        if (depth) {
            p = index_child(p) ? (unsigned char *)cache_peek(index_child(p)) : NULL;
            if (!p)
                return false;
            continue;
        }
        unsigned length = half(p + 4), delta = logical - word(p);
        if (length > 32768 || delta >= length)
            return true;
        size_t start = leaf_start(p);
        if (!start || start + length > blocks)
            return false;
        *e = (struct extent){start + delta, delta, length - delta};
        return true;
    }
}

static bool extent_steady(struct inode *n, unsigned logical, struct extent *e)
{
    for (unsigned tries = 0; tries < 100; tries++) {
        unsigned seq = inode_look(n);
        bool found = extent_fast(n, logical, e);
        if (inode_seen(n, seq))
            return found;
        cpu_relax();
    }
    return false;
}

bool disk_read_fast(struct space *s, struct inode *n, uintptr_t va, size_t len, size_t pos)
{
    struct extent e = {0};
    while (len) {
        size_t count = PAGE_SIZE - pos % PAGE_SIZE;
        if (count > len)
            count = len;
        if (!e.run && !extent_steady(n, pos / PAGE_SIZE, &e))
            return false;
        char *page = e.block ? cache_peek(e.block++) : zero_page;
        e.run--;
        if (!page || !user_fast(s, va, page + pos % PAGE_SIZE, count, true))
            return false;
        pos += count;
        va += count;
        len -= count;
    }
    return true;
}

// The same into kernel memory, within the file.
bool disk_peek(struct inode *n, size_t pos, void *buf, size_t len)
{
    struct extent e = {0};
    if (ext_busy == n)
        return false;
    if (n->ext->fast)
        return !ext_copy(n, pos, buf, len);
    for (char *to = buf; len;) {
        size_t count = PAGE_SIZE - pos % PAGE_SIZE;
        if (count > len)
            count = len;
        if (!e.run && !extent_fast(n, pos / PAGE_SIZE, &e))
            return false;
        char *page = e.block ? cache_peek(e.block++) : zero_page;
        e.run--;
        if (!page)
            return false;
        memcpy(to, page + pos % PAGE_SIZE, count);
        pos += count;
        to += count;
        len -= count;
    }
    return true;
}

// Keep the readahead window right for the first block that is not resident.
void disk_was_read(struct inode *n, size_t from, size_t to)
{
    for (size_t i = from / PAGE_SIZE; i <= (to - 1) / PAGE_SIZE; i++)
        ahead(n, i, 1);
}
