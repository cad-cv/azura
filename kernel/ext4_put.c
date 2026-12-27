// ext_write_shared: write to an ext4 file under a share of the kernel lock.
// It overwrites resident blocks and adds blocks at the end of a file whose
// extents fit into the inode. First it finds, checks and reserves everything,
// and it gives that back if anything is missing.
#include "ext4_share.h"
#include <kernel/boot.h>
#include <kernel/fast.h>
#include <kernel/smp.h>

struct plan {
    struct buffer *page[SHARE_PAGES]; // of each block, in order
    unsigned old, count; // the first ones exist already
    byte root[60]; // with the new blocks
};

// Extents of the root as they are after adding a run at the end. False if
// there is one beyond the end already, or no room.
static bool extend(byte *root, size_t logical, size_t start, unsigned len)
{
    unsigned count = half(root + 2);
    byte *last = root + count * 12;
    if (count && word(last) + (half(last + 4) > 32768 ? half(last + 4) - 32768 : half(last + 4)) > logical)
        return false;
    if (count && half(last + 4) + len <= 32768 && word(last) + half(last + 4) == logical &&
        leaf_start(last) + half(last + 4) == start) {
        put16(last + 4, half(last + 4) + len);
        return true;
    }
    if (count == half(root + 4) || count >= 4)
        return false;
    last += 12;
    put32(last, logical);
    put16(last + 4, len);
    put_start(last, start);
    put16(root + 2, count + 1);
    return true;
}

static bool allocate(struct inode *n, struct plan *p, size_t logical)
{
    unsigned want = p->count - p->old, got = 0, runs = 0, count = half(p->root + 2);
    const byte *last = p->root + count * 12;
    size_t goal = count ? leaf_start(last) + half(last + 4) : 0;

    struct {
        size_t start;
        unsigned len;
    } run[4];

    if (half(p->root) != 0xf30a || half(p->root + 6) || count > 4 || !cache_stock(p->page + p->old, want))
        return false;
    bool ok = true;
    while (ok && got < want && runs < 4) {
        unsigned len = ext_take_blocks(n, goal, want - got, &run[runs].start);
        if (!len)
            break;
        size_t start = run[runs].start;
        run[runs++].len = len;
        ok = extend(p->root, logical + got, start, len);
        for (unsigned i = 0; i < len; i++)
            p->page[p->old + got + i]->block = start + i;
        got += len;
        goal = start + len;
    }
    if (ok && got == want && cache_place(p->page + p->old, want))
        return true;
    while (runs--)
        ext_untake_blocks(run[runs].start, run[runs].len);
    cache_unstock(p->page + p->old, want);
    return false;
}

bool ext_write_shared(struct inode *n, struct space *s, uintptr_t from, size_t len, size_t pos)
{
    size_t first = pos / PAGE_SIZE, end = (pos + len - 1) / PAGE_SIZE + 1, old = (n->size + PAGE_SIZE - 1) / PAGE_SIZE;
    struct plan p = {.count = end - first};
    struct extent e = {0};
    struct buffer *row;
    byte *raw;
    if (!ext_writable || n->ext->fast || end >= UINT32_MAX || cache_full_of_dirt() || !journal_shared() ||
        !(row = ext_row(n->ino, &raw)))
        return false;
    for (; p.old < p.count && first + p.old < old; p.old++, e.run--, e.block++)
        if ((!e.run && (!extent_fast(n, first + p.old, &e) || !e.block)) || !(p.page[p.old] = buffer_open(e.block)))
            return false; // a hole, or not in memory
    if (p.old < p.count) {
        memcpy(p.root, n->ext->root, sizeof p.root);
        if (!allocate(n, &p, first + p.old))
            return false;
    }
    // From here on nothing can fail. Readers must not see half of an overwrite,
    // but need not wait for data behind the end.
    bool over = pos < n->size;
    if (over)
        inode_edit(n);
    for (size_t i = 0, at = pos, done = 0; i < p.count; i++) {
        size_t off = at % PAGE_SIZE, part = PAGE_SIZE - off < len - done ? PAGE_SIZE - off : len - done;
        char *page = p.page[i]->page;
        if (i >= p.old && off + part < PAGE_SIZE)
            memset(page + off + part, 0, PAGE_SIZE - off - part);
        if (!user_fast(s, from + done, page + off, part, false))
            panic("user memory went away during a write");
        if (i < p.old)
            cache_dirty(p.page[i]);
        at += part;
        done += part;
    }
    if (!over)
        inode_edit(n);
    if (p.old < p.count) {
        memcpy(n->ext->root, p.root, sizeof p.root);
        n->ext->sectors += (p.count - p.old) * 8;
    }
    if (pos + len > n->size) // readers look at the size first
        __atomic_store_n(&n->size, pos + len, __ATOMIC_RELEASE);
    stamp(n, MODIFY | CHANGE);
    inode_done(n);
    ext_image(raw, n);
    journal_add(row);
    return true;
}
