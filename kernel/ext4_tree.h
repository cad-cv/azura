// Extent trees of ext4 files, for kernel/ext4_tree.c and kernel/ext4_extent.c.
#pragma once
#include "journal.h"

#define DEEPEST 2 // more levels are only read
#define FAN 340

// Consecutive blocks of a file that also follow each other on the disk.
struct run {
    size_t start, logical;
    unsigned len;
    bool unwritten;
};

// The nodes from the root to a leaf, all held. at is the entry on the way, or
// the last one that starts at or before the block; the first entry is 1.
struct path {
    byte *node[DEEPEST + 1];
    size_t id[DEEPEST + 1];
    unsigned at[DEEPEST + 1], depth;
    bool dirty[DEEPEST + 1];
};

static inline byte *entry(byte *node, unsigned i)
{
    return node + i * 12;
}

static inline unsigned used(const byte *node)
{
    return half(node + 2);
}

static inline size_t ends(struct run r)
{
    return r.logical + r.len;
}

int tree_walk(struct inode *n, size_t logical, struct path *p); // -EOPNOTSUPP if it is too deep
void tree_release(struct path *p);
struct run tree_run(const byte *entry);
size_t tree_next(const struct path *p); // first block of the entry behind the path
// Put runs in at a logical block, in place of the entry there or beside it.
int tree_put(struct inode *n, size_t logical, const struct run *runs, unsigned count, bool replace);
int tree_tidy(struct inode *n, size_t logical); // join small nodes around a block
