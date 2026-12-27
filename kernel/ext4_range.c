// Operations on parts of a file: ext_fallocate reserves, punches and zeroes
// ranges, ext_seek finds data and holes, ext_writeout serves O_DIRECT.
#include "journal.h"

#define KEEP_SIZE 1
#define PUNCH 2
#define ZERO 16

// Clear bytes within one block that has data.
static int clear(struct inode *n, size_t pos, size_t end)
{
    size_t block;
    if (pos >= end)
        return 0;
    if (ext_block(n, pos / PAGE_SIZE, &block))
        return -EIO;
    if (!block)
        return 0;
    byte *p = block_hold(block, false);
    if (!p)
        return -EIO;
    memset(p + pos % PAGE_SIZE, 0, end - pos);
    block_put(p, true);
    return 0;
}

// Make a range read as zeros. Whole blocks leave the file or, with keep, stay
// reserved. Mappings let go of them before and ask again once ext_busy ends.
static int blank(struct inode *n, size_t pos, size_t end, bool keep, size_t *to)
{
    size_t first = (pos + PAGE_SIZE - 1) / PAGE_SIZE, last = end / PAGE_SIZE;
    int err;
    if (first > last)
        return clear(n, pos, end);
    if ((err = clear(n, pos, first * PAGE_SIZE)) || (err = clear(n, last * PAGE_SIZE, end)) || first == last)
        return err;
    region_zap(n, first, last, false);
    if (*to > last)
        *to = last;
    return ext_carve(n, first, to, keep);
}

// One transaction of it. from and to are what earlier ones left to do.
static int allocate(struct inode *n, unsigned mode, size_t pos, size_t len, size_t *from, size_t *to)
{
    size_t end = pos + len;
    int err = 0;
    if (mode & PUNCH) {
        // The last block of the file is whole if nothing follows in it.
        if (pos < n->size)
            err = blank(n, pos, end < n->size ? end : (n->size + PAGE_SIZE - 1) / PAGE_SIZE * PAGE_SIZE, false, to);
    } else
        err = ext_edit(n, from, (end + PAGE_SIZE - 1) / PAGE_SIZE, true);
    if (!err && (mode & ZERO))
        err = blank(n, pos, end, true, to);
    if (err) {
        int saved = ext_writable ? ext_store(n) : 0;
        return saved ? saved : err;
    }
    if (!(mode & KEEP_SIZE) && end > n->size)
        return ext_truncate(n, end);
    stamp(n, MODIFY | CHANGE);
    return ext_store(n);
}

int ext_fallocate(struct inode *n, unsigned mode, size_t pos, size_t len)
{
    bool again = false;
    int err;
    if (mode > KEEP_SIZE && mode != (PUNCH | KEEP_SIZE) && mode != ZERO && mode != (ZERO | KEEP_SIZE))
        return -EOPNOTSUPP;
    if (!len || (long)pos < 0 || (long)len < 0)
        return -EINVAL;
    if (pos + len > UINT32_MAX * PAGE_SIZE)
        return -EFBIG;
    if (region_text(n, false))
        return -ETXTBSY;
    size_t from = pos / PAGE_SIZE, to = SIZE_MAX, last = (pos + len + PAGE_SIZE - 1) / PAGE_SIZE, there;
    if (!(mode & PUNCH) && last - from > ext_spare.blocks) {
        // Do not fill the volume first just to find that out.
        if ((err = ext_mapped(n, from, last, &there)))
            return err;
        if (last - from - there > ext_spare.blocks)
            return -ENOSPC;
    }
    struct inode *held = ext_busy;
    ext_busy = n;
    do {
        cache_throttle();
        if ((err = journal_start()))
            break;
        err = allocate(n, mode, pos, len, &from, &to);
    } while (journal_stop(err, &again) || err == 1);
    ext_busy = held;
    return err;
}

// First run of written blocks that ends after from. Returns 1 if there is one.
static int written(const byte *p, unsigned from, size_t *start, size_t *end)
{
    unsigned count = half(p + 2), depth = half(p + 6);
    if (half(p) != 0xf30a || count > 340)
        return -EIO;
    for (unsigned i = 0; i < count; i++) {
        const byte *e = p + 12 + i * 12;
        if (depth) {
            if (i + 1 < count && word(e + 12) <= from)
                continue;
            byte *child = index_child(e) < blocks ? block_hold(index_child(e), false) : NULL;
            if (!child)
                return -EIO;
            int found = half(child + 6) == depth - 1 ? written(child, from, start, end) : -EIO;
            block_put(child, false);
            if (found)
                return found;
            continue;
        }
        *start = word(e);
        *end = *start + half(e + 4);
        if (half(e + 4) <= 32768 && *end > from)
            return 1;
    }
    return 0;
}

// Reserved blocks without data count as holes, like the end of the file.
long ext_seek(struct inode *n, size_t pos, bool hole)
{
    if (pos >= n->size)
        return -ENXIO;
    size_t at = pos / PAGE_SIZE, start = 0, end = 0;
    for (;;) {
        int found = n->ext->fast ? 0 : written(n->ext->root, at, &start, &end);
        if (found < 0)
            return found;
        if (!hole && (!found || start * PAGE_SIZE >= n->size))
            return -ENXIO;
        if (!hole)
            return start > at ? start * PAGE_SIZE : pos;
        if (!found || start > at)
            break;
        at = end;
    }
    size_t result = at == pos / PAGE_SIZE ? pos : at * PAGE_SIZE;
    return result < n->size ? result : n->size;
}

// Bring cached changes in a range to the device, as a direct write would.
// Durability still needs fsync, which also flushes the drive.
int disk_writeout(struct inode *n, size_t pos, size_t len)
{
    size_t end = (pos + len + PAGE_SIZE - 1) / PAGE_SIZE;
    for (size_t at = pos / PAGE_SIZE; at < end;) {
        struct extent e = {at, 0, end - at};
        if (n->ext && ext_find(n, at, &e, NULL, true))
            return -EIO;
        unsigned run = e.run < end - at ? e.run : end - at;
        int err = e.block || !n->ext ? cache_writeout(e.block, run) : 0;
        if (err)
            return err;
        at += run;
    }
    return 0;
}
