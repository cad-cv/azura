// Reserve contiguous bitmap runs and update both levels of free counts.
// Pin all participants before editing. flex_bg bitmaps use absolute addresses.
#include "journal.h"

// First bit in [i, end) that is set or clear, or end. The bitmap page is word
// aligned. held is the number of bit zero on the volume, if freed blocks must
// wait there and count as set.
static unsigned find_bit(const byte *map, unsigned i, unsigned end, size_t held, bool set)
{
    while (i < end) {
        uint64_t bits = ((const uint64_t *)map)[i / 64];
        if (held != SIZE_MAX)
            bits |= journal_held(held + i / 64 * 64);
        bits = (set ? bits : ~bits) >> (i % 64);
        if (bits) {
            i += __builtin_ctzl(bits);
            return i < end ? i : end;
        }
        i = (i | 63) + 1;
    }
    return end;
}

static void flip(byte *map, unsigned i, unsigned end)
{
    for (unsigned stop; i < end; i = stop) {
        stop = (i | 63) + 1 < end ? (i | 63) + 1 : end;
        ((uint64_t *)map)[i / 64] ^= ~0UL >> (64 - (stop - i)) << (i % 64);
    }
}

// Find a run of up to want bits to take, near from, or check the ones to give
// back. Only a bitmap that was never written changes here: until that is
// logged, both the bitmap and the descriptor may still be dropped.
int slice_find(struct slice *s, unsigned from, unsigned want)
{
    size_t unit = s->ino ? per_group : bpg, base = s->group * unit, left = (s->ino ? inodes : blocks) - base;
    unsigned limit = left < unit ? left : unit, i = from;
    size_t held = s->ino || !s->take ? SIZE_MAX : base;
    s->free = group_count(s->desc, s->ino ? FREE_INODES : FREE_BLOCKS);
    if (s->take) {
        s->fresh = s->ino ? group_inodes(s->map, s->desc) : group_blocks(s->map, s->desc, s->group, limit);
        if (s->ino && from > group_touched(s->desc))
            from = group_touched(s->desc);
        i = find_bit(s->map, from, limit, held, false);
        if (i == limit) {
            i = find_bit(s->map, 0, from, held, false);
            if (i == from)
                return -ENOSPC; // The free ones all wait for a commit.
        }
    }
    unsigned end = want < limit - i ? i + want : limit;
    s->at = i;
    s->len = find_bit(s->map, i, end, held, s->take) - i;
    return !s->len || (!s->take && s->len != want) || (s->take && s->len > s->free) ? -EIO : 0;
}

// Without the totals of the volume. dir: the inode of a directory.
void slice_apply(struct slice *s, bool dir)
{
    bool ino = s->ino, take = s->take;
    unsigned group = s->group;
    flip(s->map, s->at, s->at + s->len);
    if (!take)
        group_full(ino, group, false);
    int delta = take ? -(int)s->len : (int)s->len;
    group_set(s->desc, ino ? FREE_INODES : FREE_BLOCKS, s->free + delta);
    if (ino && dir)
        group_set(s->desc, USED_DIRS, group_count(s->desc, USED_DIRS) - delta);
    if (ino && take)
        group_touch(s->desc, s->at + s->len - 1);
}

void ext_counts(byte *super)
{
    put32(super + 1024 + 16, ext_spare.inodes);
    put32(super + 1024 + 12, ext_spare.blocks);
    if (desc_size >= 64)
        put32(super + 1024 + 344, ext_spare.blocks >> 32);
}

static int change(bool ino, bool dir, unsigned group, unsigned from, size_t *start, unsigned *count, bool take)
{
    struct slice s = {.ino = ino, .take = take, .group = group, .desc = group_hold(group)};
    byte *desc = s.desc;
    if (!desc)
        return -EIO;
    if (take && !group_count(desc, ino ? FREE_INODES : FREE_BLOCKS)) {
        group_full(ino, group, true);
        block_put(desc, false);
        return -ENOSPC;
    }
    size_t addr = group_place(desc, ino ? INODE_MAP : BLOCK_MAP);
    s.map = addr && addr < blocks ? block_hold(addr, false) : NULL;
    byte *sb = block_hold(0, false);
    int err = s.map && sb ? slice_find(&s, from, *count) : -EIO;
    if (!err) {
        slice_apply(&s, dir);
        if (ino)
            ext_spare.inodes += take ? -s.len : s.len;
        else
            ext_spare.blocks += take ? -(size_t)s.len : s.len;
        ext_counts(sb);
        size_t base = (size_t)group * (ino ? per_group : bpg);
        if (!take && !ino)
            journal_freed(base + s.at, s.len);
        *start = base + s.at + ino;
        *count = s.len;
    }
    if (sb)
        block_done(sb, !err);
    if (s.map)
        block_done(s.map, !err || s.fresh);
    group_done(desc, group, !err || s.fresh);
    return err;
}

int ext_take(bool ino, bool dir, size_t goal, size_t *start, unsigned *count)
{
    size_t unit = ino ? per_group : bpg, total = ino ? inodes : blocks;
    unsigned groups = (total - 1) / unit + 1;
    if (goal >= total)
        goal = 0;
    unsigned first = goal / unit;
    // The rest of the first group, then all others up to the end and from the start.
    for (unsigned pass = 0; pass < 2; pass++) {
        unsigned stop = pass ? first : groups;
        for (unsigned i = pass ? 0 : first; (i = group_next(ino, i, stop)) < stop; i++) {
            int err = change(ino, dir, i, !pass && i == first ? goal % unit : 0, start, count, true);
            if (err != -ENOSPC)
                return err;
        }
    }
    return -ENOSPC;
}

int ext_free(bool ino, bool dir, size_t start, size_t count)
{
    size_t unit = ino ? per_group : bpg;
    if (!ino)
        cache_discard(start, count);
    for (size_t pos = start - ino; count;) {
        unsigned len = unit - pos % unit;
        if (len > count)
            len = count;
        int err = change(ino, dir, pos / unit, pos % unit, &start, &len, false);
        if (err)
            return err;
        count -= len;
        pos += len;
    }
    return 0;
}

int ext_free_meta(size_t block)
{
    journal_revoke(block);
    return ext_free(false, false, block, 1);
}

byte *ext_raw(unsigned ino)
{
    unsigned group = (ino - 1) / per_group;
    unsigned pos = ((ino - 1) % per_group) * inode_size;
    byte *desc = group_hold(group);
    if (!desc)
        return NULL;
    size_t table = group_place(desc, INODE_TABLE) + pos / PAGE_SIZE;
    block_put(desc, false);
    byte *page = table < blocks ? block_hold(table, false) : NULL;
    return page ? page + pos % PAGE_SIZE : NULL;
}

// What the inode table says about an inode in memory.
void ext_image(byte *p, struct inode *n)
{
    struct ext_inode *x = n->ext;
    put16(p, n->mode);
    put16(p + 2, n->uid);
    put16(p + 120, n->uid >> 16);
    put16(p + 24, n->gid);
    put16(p + 122, n->gid >> 16);
    put32(p + 4, n->size);
    put32(p + 108, n->size >> 32);
    put16(p + 26, n->links);
    size_t sectors = x->sectors;
    if (x->flags & 0x40000)
        sectors /= 8;
    put32(p + 28, sectors);
    put16(p + 116, sectors >> 32);
    put32(p + 32, x->flags);
    memcpy(p + 40, x->root, 60);
    const unsigned offsets[] = {8, 16, 12}, extras[] = {140, 136, 132};
    for (unsigned i = 0; i < 3; i++) {
        long sec = n->times[i * 2];
        put32(p + offsets[i], sec);
        if (inode_size > 128 && half(p + 128) >= extras[i] + 4 - 128)
            put32(p + extras[i], (n->times[i * 2 + 1] << 2) | (((sec - (int32_t)sec) >> 32) & 3));
    }
}

int ext_store(struct inode *n)
{
    if (!n->ext)
        return 0;
    if (!ext_writable)
        return -EROFS;
    byte *p = ext_raw(n->ino);
    if (!p)
        return -EIO;
    ext_image(p, n);
    block_log(p);
    return 0;
}

int ext_save(struct inode *n)
{
    if (!n->ext)
        return 0;
    int err = journal_start();
    if (err)
        return err;
    err = ext_store(n);
    journal_stop(err, &(bool){true});
    return err;
}
