// Blocks of files. Work on huge files does not fit into one transaction.
// ext_edit and ext_carve then stop early and return 1: store the inode, and
// call again with the same range in the next one.
#include "ext4_tree.h"

static size_t home(struct inode *n)
{
    return (size_t)((n->ino - 1) / per_group) * bpg;
}

// Take blocks for a hole, best right behind those before it.
static int supply(struct inode *n, struct path *p, size_t first, size_t count, bool reserve)
{
    size_t goal = home(n);
    if (p->at[p->depth]) {
        struct run before = tree_run(entry(p->node[p->depth], p->at[p->depth]));
        goal = before.start + before.len;
    }
    tree_release(p);
    struct run r = {.logical = first, .unwritten = reserve, .len = count < 32768 ? count : 32768 - reserve};
    int err = ext_take(false, false, goal, &r.start, &r.len);
    if (err)
        return err;
    if ((err = tree_put(n, first, &r, 1, false))) {
        ext_free(false, false, r.start, r.len);
        return err;
    }
    n->ext->sectors += r.len * 8ul;
    return r.len;
}

// Allocate up to count blocks past every existing extent. Returns how many,
// or 0 when only ext_edit can place them. Their contents are stale.
int ext_append(struct inode *n, size_t first, unsigned count)
{
    struct path p;
    if (!ext_writable)
        return -EROFS;
    int err = tree_walk(n, first, &p);
    if (err)
        return err;
    byte *leaf = p.node[p.depth];
    unsigned at = p.at[p.depth];
    if (tree_next(&p) != SIZE_MAX || (at && ends(tree_run(entry(leaf, at))) > first)) {
        tree_release(&p);
        return 0;
    }
    return supply(n, &p, first, count, false);
}

// Give every block of a range a place on the disk. Those reserved read as
// zeros, all others become the caller's to fill. first moves along.
int ext_edit(struct inode *n, size_t *from, size_t last, bool reserve)
{
    if (!ext_writable)
        return -EROFS;
    for (bool some = false; *from < last; some = true) {
        if (some && journal_spent())
            return 1;
        size_t first = *from;
        struct path p;
        int err = tree_walk(n, first, &p);
        if (err)
            return err;
        unsigned at = p.at[p.depth];
        struct run r = at ? tree_run(entry(p.node[p.depth], at)) : (struct run){0};
        if (at && first < ends(r)) {
            tree_release(&p);
            size_t stop = last < ends(r) ? last : ends(r), pre = first - r.logical;
            if (!reserve && r.unwritten) {
                struct run parts[] = {{r.start, r.logical, pre, true},
                                      {r.start + pre, first, stop - first, false},
                                      {r.start + (stop - r.logical), stop, ends(r) - stop, true}};
                if ((err = tree_put(n, first, parts, 3, true)))
                    return err;
            }
            *from = stop;
            continue;
        }
        size_t next = tree_next(&p), stop = last < next ? last : next;
        int got = supply(n, &p, first, stop - first, reserve);
        if (got < 0)
            return got;
        *from += got;
    }
    return 0;
}

// Take the logical blocks from first up to last away from a file, or keep
// them allocated but unwritten. The tree lets go of blocks before they are
// free. This works from the end, and last moves along.
int ext_carve(struct inode *n, size_t first, size_t *to, bool unwritten)
{
    if (n->ext->fast)
        return 0;
    for (bool some = false; first < *to; some = true) {
        if (some && journal_spent())
            return 1;
        size_t last = *to;
        struct path p;
        int err = tree_walk(n, last - 1, &p);
        if (err)
            return err;
        unsigned at = p.at[p.depth];
        struct run r = at ? tree_run(entry(p.node[p.depth], at)) : (struct run){0};
        tree_release(&p);
        if (!at || ends(r) <= first)
            return 0;
        size_t low = first > r.logical ? first : r.logical, high = last < ends(r) ? last : ends(r);
        *to = low;
        if (unwritten && r.unwritten)
            continue;
        // An unwritten run holds one block less than a written one.
        size_t start = r.start + (low - r.logical), middle = high - low > 32767 ? high - 1 : high;
        struct run parts[] = {{r.start, r.logical, low - r.logical, r.unwritten},
                              {start, low, unwritten ? middle - low : 0, true},
                              {start + (middle - low), middle, unwritten ? high - middle : 0, true},
                              {start + (high - low), high, ends(r) - high, r.unwritten}};
        if ((err = tree_put(n, low, parts, 4, true))) {
            *to = high;
            return err;
        }
        if (unwritten)
            continue;
        n->ext->sectors -= (high - low) * 8;
        // Directory and link blocks were logged like other metadata.
        for (size_t i = start; (n->mode & 0170000) != REG && i < start + (high - low); i++)
            journal_revoke(i);
        if ((err = ext_free(false, false, start, high - low)) || (err = tree_tidy(n, low)))
            return err;
    }
    return 0;
}

// Drop everything beyond the retained prefix, also reservations past EOF.
int ext_trim(struct inode *n, size_t keep)
{
    return ext_carve(n, keep, &(size_t){SIZE_MAX}, false);
}

// How many blocks of a range have a place on the disk.
int ext_mapped(struct inode *n, size_t first, size_t last, size_t *count)
{
    *count = 0;
    while (first < last) {
        struct path p;
        int err = tree_walk(n, first, &p);
        if (err)
            return err;
        unsigned at = p.at[p.depth];
        struct run r = at ? tree_run(entry(p.node[p.depth], at)) : (struct run){0};
        size_t next = tree_next(&p), end = last < ends(r) ? last : ends(r);
        tree_release(&p);
        if (first < end)
            *count += end - first;
        first = next;
    }
    return 0;
}
