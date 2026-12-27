// Blocks and inodes of ext4 for sharers of the kernel lock. A group of blocks
// has a lock, hashed by its number, for its bitmaps and its descriptor. The
// totals are atomic, ext_counts copies them into the superblock at a commit.
// A CPU takes blocks for several small files at once and gives back those of
// several deleted ones, see lot.h.
#include "ext4_share.h"
#include "lot.h"
#include <kernel/share.h>
#include <kernel/boot.h>
#include <kernel/smp.h>

#define TRACTS 256
#define WINDOW 64 // most blocks a CPU takes in advance
#define SPOTS 16 // places in a group where the files of different CPUs begin

static struct tract {
    struct spin lock;
    unsigned group, barren; // plus one: all that is free there waits for this commit
} __attribute__((aligned(64))) tracts[TRACTS];

static struct tract *tract(unsigned group)
{
    return &tracts[group % TRACTS];
}

static bool describe(struct slice *s, struct buffer **desc)
{
    unsigned offset;
    size_t at = group_home(s->group, &offset);
    if (at >= blocks || !(*desc = buffer_ready(at)))
        return false;
    s->desc = (byte *)(*desc)->page + offset;
    return true;
}

// The ordinary path may find room elsewhere and never need this bitmap.
static void load(void *at)
{
    if (!buffer_find((size_t)at))
        cache_prefetch((size_t)at, 1);
}

static bool resident(struct slice *s, struct buffer **desc, struct buffer **map)
{
    if (!describe(s, desc))
        return false;
    size_t at = group_place(s->desc, s->ino ? INODE_MAP : BLOCK_MAP);
    if (!at || at >= blocks)
        return false;
    if (!(*map = buffer_ready(at))) {
        if (!buffer_find(at))
            share_later(load, (void *)at);
        return false;
    }
    s->map = (byte *)(*map)->page;
    return true;
}

static void total(struct slice *s, unsigned count, bool add)
{
    if (s->ino)
        __atomic_fetch_add(&ext_spare.inodes, add ? count : -count, __ATOMIC_RELAXED);
    else
        __atomic_fetch_add(&ext_spare.blocks, add ? (size_t)count : -(size_t)count, __ATOMIC_RELAXED);
}

static void finish(struct slice *s, struct buffer *desc, struct buffer *map)
{
    group_seal(s->desc, s->group);
    journal_add(desc);
    journal_add(map);
}

struct buffer *ext_row(unsigned ino, byte **raw)
{
    unsigned group = (ino - 1) / per_group, pos = (ino - 1) % per_group * inode_size, offset;
    struct buffer *desc = buffer_ready(group_home(group, &offset));
    if (!desc)
        return NULL;
    size_t at = group_place((byte *)desc->page + offset, INODE_TABLE) + pos / PAGE_SIZE;
    struct buffer *b = at < blocks ? buffer_ready(at) : NULL;
    *raw = b ? (byte *)b->page + pos % PAGE_SIZE : NULL;
    return b;
}

// First fit near the goal, in this group and a few behind it. A group that had
// nothing is left alone until a commit gives back what was freed there.
static unsigned grab(size_t goal, unsigned want, size_t *start)
{
    unsigned groups = (blocks - 1) / bpg + 1, group = goal / bpg, from = goal % bpg;
    struct buffer *super = buffer_ready(0), *desc, *map;
    for (unsigned tries = 0; super && tries < 8 && tries < groups; tries++, from = 0, group = (group + 1) % groups) {
        struct slice s = {.take = true, .group = group};
        struct tract *t = tract(group);
        unsigned now = journal.committed + 1;
        if (!describe(&s, &desc))
            return 0;
        if (!group_count(s.desc, FREE_BLOCKS))
            continue; // its bitmap need not be in memory
        if (!resident(&s, &desc, &map))
            return 0;
        spin_lock(&t->lock, RANK_GROUP);
        int err = -ENOSPC;
        if (t->group != group + 1 || t->barren != now)
            err = group_count(s.desc, FREE_BLOCKS) ? slice_find(&s, from, want) : -ENOSPC;
        if (!err)
            slice_apply(&s, false);
        else if (err == -ENOSPC) {
            t->group = group + 1;
            t->barren = now;
        }
        if (!err || s.fresh)
            finish(&s, desc, map);
        spin_unlock(&t->lock);
        if (!err) {
            total(&s, s.len, false);
            journal_add(super);
            *start = (size_t)group * bpg + s.at;
            return s.len;
        }
        if (err != -ENOSPC || s.fresh)
            break;
    }
    return 0;
}

// The parts of a range by group. held: the blocks may only be used again after
// the next commit.
static bool each_part(size_t start, size_t count, bool (*part)(struct slice *, unsigned from, unsigned len, bool held),
                      bool held)
{
    for (unsigned len; count; start += len, count -= len) {
        unsigned from = start % bpg;
        struct slice s = {.group = start / bpg};
        len = bpg - from < count ? bpg - from : count;
        if (!part(&s, from, len, held))
            return false;
    }
    return true;
}

static bool check(struct slice *s, unsigned from, unsigned len, bool held)
{
    struct buffer *desc, *map;
    (void)held;
    return resident(s, &desc, &map) && !slice_find(s, from, len);
}

// On a damaged volume two files may have had the same block.
static void complain(void *what)
{
    klog(KERN_ERR, "[ext4] %s freed twice, run e2fsck", (const char *)what);
}

static bool give(struct slice *s, unsigned from, unsigned len, bool held)
{
    struct buffer *desc, *map;
    struct tract *t = tract(s->group);
    if (!resident(s, &desc, &map))
        panic("an ext4 bitmap went away");
    spin_lock(&t->lock, RANK_GROUP);
    bool ok = !slice_find(s, from, len);
    if (ok) {
        slice_apply(s, false);
        if (held) // before anybody can find them clear in the bitmap
            journal_freed(s->group * (size_t)bpg + from, len);
        finish(s, desc, map);
    }
    spin_unlock(&t->lock);
    if (ok)
        total(s, len, true);
    else
        share_later(complain, s->ino ? "inode" : "block");
    return true;
}

// The next blocks of the window of this CPU. The window grows while nobody
// takes the kernel lock, which gives back the rest of it.
unsigned ext_take_blocks(struct inode *n, size_t goal, unsigned want, size_t *start)
{
    struct lot *l = lot_own();
    unsigned home = (n->ino - 1) / per_group;
    // Stay near the inodes: after a commit there is room again.
    if (!goal && (l->home != home + 1 || (!l->left && l->committed != journal.committed))) {
        ext_untake_blocks(l->start, l->left);
        l->home = home + 1;
        l->committed = journal.committed;
        l->start = (size_t)home * bpg + this_cpu()->id % SPOTS * (bpg / SPOTS);
        l->left = l->last = 0;
    }
    if (goal && goal != l->start)
        return grab(goal < blocks ? goal : (size_t)home * bpg, want, start);
    if (!l->left) {
        unsigned size = l->last * 2 < WINDOW ? l->last * 2 : WINDOW;
        size = size < want ? want : size;
        l->left = grab(l->start < blocks ? l->start : (size_t)home * bpg, size, &l->start);
        if (!l->left)
            return 0;
        l->last = size;
    }
    want = want < l->left ? want : l->left;
    *start = l->start;
    l->start += want;
    l->left -= want;
    return want;
}

void ext_untake_blocks(size_t start, unsigned count)
{
    each_part(start, count, give, false);
}

bool ext_freeable_blocks(size_t start, size_t count)
{
    return start && start < blocks && count <= blocks - start && buffer_ready(0) && journal_freeable(start, count) &&
           each_part(start, count, check, true);
}

static void free_runs(struct lot *l)
{
    while (l->runs) {
        l->runs--;
        each_part(l->run[l->runs].start, l->run[l->runs].len, give, true);
    }
    l->gone = 0;
}

// The change to come belongs to this transaction, so its blocks join it now.
static bool announce(struct slice *s, unsigned from, unsigned len, bool held)
{
    struct buffer *desc, *map;
    (void)from, (void)len, (void)held;
    if (resident(s, &desc, &map)) {
        journal_add(desc);
        journal_add(map);
    }
    return true;
}

void ext_free_blocks(size_t start, size_t count)
{
    struct lot *l = lot_own();
    cache_dead(start, count);
    journal_add(buffer_ready(0));
    if (l->gone + count > WINDOW * 4)
        free_runs(l);
    each_part(start, count, announce, true);
    l->gone += count;
    if (l->runs && l->run[l->runs - 1].start + l->run[l->runs - 1].len == start) {
        l->run[l->runs - 1].len += count;
        return;
    }
    if (l->runs == LOT_RUNS) {
        free_runs(l);
        l->gone = count;
    }
    l->run[l->runs].start = start;
    l->run[l->runs++].len = count;
}

unsigned ext_take_inode(unsigned near, struct buffer **row, byte **raw)
{
    struct slice s = {.ino = true, .take = true, .group = (near - 1) / per_group};
    struct buffer *super = buffer_ready(0), *desc, *map;
    struct tract *t = tract(s.group);
    struct lot *l = lot_own();
    // One that this CPU deleted just now, its bit is still set.
    if (l->inode_count && (l->inode[l->inode_count - 1] - 1) / per_group == s.group &&
        (*row = ext_row(l->inode[l->inode_count - 1], raw)))
        return l->inode[--l->inode_count];
    if (!super || !resident(&s, &desc, &map))
        return 0;
    unsigned ino = 0;
    spin_lock(&t->lock, RANK_GROUP);
    // A bitmap that was never written, or no free inode here, is rare.
    if (group_count(s.desc, FREE_INODES) && !slice_find(&s, (near - 1) % per_group, 1) && !s.fresh) {
        ino = s.group * per_group + s.at + 1;
        if ((*row = ext_row(ino, raw)))
            slice_apply(&s, false);
        else
            ino = 0;
    }
    if (ino || s.fresh)
        finish(&s, desc, map);
    spin_unlock(&t->lock);
    if (ino) {
        total(&s, 1, false);
        journal_add(super);
    }
    return ino;
}

bool ext_freeable_inode(unsigned ino)
{
    struct slice s = {.ino = true, .group = (ino - 1) / per_group};
    struct buffer *desc, *map;
    return buffer_ready(0) && resident(&s, &desc, &map) && !slice_find(&s, (ino - 1) % per_group, 1);
}

static void free_inodes(struct lot *l, unsigned keep)
{
    while (l->inode_count > keep) {
        unsigned ino = l->inode[--l->inode_count];
        give(&(struct slice){.ino = true, .group = (ino - 1) / per_group}, (ino - 1) % per_group, 1, false);
    }
}

void ext_free_inode(unsigned ino)
{
    struct lot *l = lot_own();
    if (l->inode_count == LOT_INODES)
        free_inodes(l, LOT_INODES / 2);
    l->inode[l->inode_count++] = ino;
    announce(&(struct slice){.ino = true, .group = (ino - 1) / per_group}, 0, 1, false);
    journal_add(buffer_ready(0));
}

void ext_fold(struct lot *l)
{
    ext_untake_blocks(l->start, l->left);
    l->left = l->last = 0;
    free_runs(l);
    free_inodes(l, 0);
}
