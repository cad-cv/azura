// Extent trees, edited in place. All blocks are held before the first change,
// so that a reader between two waits finds a tree that is whole. Every step
// leaves a valid tree.
#include "ext4_tree.h"

static unsigned capacity(unsigned level)
{
    return level ? FAN : 4;
}

static size_t key(const byte *node, unsigned i)
{
    return word(node + i * 12);
}

void tree_release(struct path *p)
{
    for (unsigned i = 1; i <= p->depth; i++)
        if (p->node[i])
            block_done(p->node[i], p->dirty[i]);
}

static bool intact(const byte *node, unsigned depth, unsigned max)
{
    return half(node) == 0xf30a && half(node + 6) == depth && used(node) <= max && (!depth || used(node));
}

int tree_walk(struct inode *n, size_t logical, struct path *p)
{
    *p = (struct path){.node = {n->ext->root}, .depth = half(n->ext->root + 6)};
    if (p->depth > DEEPEST) {
        p->depth = 0;
        return -EOPNOTSUPP;
    }
    for (unsigned i = 0;; i++) {
        byte *node = p->node[i];
        if (!node || !intact(node, p->depth - i, capacity(i)))
            break;
        unsigned low = 0, high = used(node);
        while (low < high) {
            unsigned middle = (low + high + 1) / 2;
            if (key(node, middle) <= logical)
                low = middle;
            else
                high = middle - 1;
        }
        p->at[i] = low;
        if (i == p->depth)
            return 0;
        p->at[i] = low ? low : 1;
        p->id[i + 1] = index_child(entry(node, p->at[i]));
        if (p->id[i + 1] && p->id[i + 1] < blocks)
            p->node[i + 1] = block_hold(p->id[i + 1], false);
    }
    tree_release(p);
    return -EIO;
}

struct run tree_run(const byte *e)
{
    unsigned len = half(e + 4);
    bool unwritten = len > 32768;
    return (struct run){leaf_start(e), word(e), unwritten ? len - 32768 : len, unwritten};
}

static void store(byte *e, struct run r)
{
    put32(e, r.logical);
    put16(e + 4, r.len + (r.unwritten ? 32768 : 0));
    put_start(e, r.start);
}

size_t tree_next(const struct path *p)
{
    for (unsigned i = p->depth + 1; i--;)
        if (p->at[i] < used(p->node[i]))
            return key(p->node[i], p->at[i] + 1);
    return SIZE_MAX;
}

// Replace entries, given as a gap between the ones that stay, by room for others.
static void shift(byte *node, unsigned from, unsigned old, unsigned new)
{
    unsigned count = used(node);
    memmove(entry(node, from + new), entry(node, from + old), (count + 1 - from - old) * 12);
    if (new < old)
        memset(entry(node, count + 1 - (old - new)), 0, (old - new) * 12);
    put16(node + 2, count + new - old);
}

// The first block of a node is repeated in all the nodes above it.
static void mend(struct path *p, unsigned level)
{
    for (; level && used(p->node[level]); level--) {
        byte *up = entry(p->node[level - 1], p->at[level - 1]);
        if (word(up) == key(p->node[level], 1))
            return;
        put32(up, key(p->node[level], 1));
        p->dirty[level - 1] = true;
        if (p->at[level - 1] != 1)
            return;
    }
}

static void header(byte *node, unsigned depth, unsigned count, unsigned max)
{
    put16(node, 0xf30a);
    put16(node + 2, count);
    put16(node + 4, max);
    put16(node + 6, depth);
    put32(node + 8, 0);
}

static byte *new_node(struct inode *n, struct path *p, size_t *id, int *err)
{
    unsigned count = 1;
    size_t goal = p->depth ? p->id[p->depth] : leaf_start(entry(p->node[0], 1));
    if ((*err = ext_take(false, false, goal, id, &count)))
        return NULL;
    byte *node = block_hold(*id, true);
    if (!node) {
        ext_free_meta(*id);
        *err = -EIO;
        return NULL;
    }
    n->ext->sectors += 8;
    return node;
}

// One step towards a free entry in the leaf of this path, which it releases:
// split the uppermost full node whose parent has room, or add a level.
static int make_room(struct inode *n, struct path *p)
{
    unsigned level = p->depth;
    while (level && used(p->node[level - 1]) == capacity(level - 1))
        level--;
    size_t id;
    int err = -EFBIG;
    byte *node = level || p->depth < DEEPEST ? new_node(n, p, &id, &err) : NULL;
    if (!node) {
        tree_release(p);
        return err;
    }
    if (!level) {
        byte *root = p->node[0];
        memcpy(node, root, 60);
        put16(node + 4, FAN);
        memset(root + 24, 0, 36);
        put_child(entry(root, 1), id);
        header(root, p->depth + 1, 1, 4);
    } else {
        // Behind the last entry of all, the new node takes just one with it.
        byte *full = p->node[level], *up = p->node[level - 1];
        unsigned count = used(full), keep = p->at[level] == count ? count - 1 : count / 2;
        header(node, half(full + 6), count - keep, FAN);
        memcpy(entry(node, 1), entry(full, keep + 1), (count - keep) * 12);
        shift(full, keep + 1, count - keep, 0);
        unsigned at = p->at[level - 1] + 1;
        shift(up, at, 0, 1);
        memset(entry(up, at), 0, 12);
        put32(entry(up, at), key(node, 1));
        put_child(entry(up, at), id);
        p->dirty[level] = p->dirty[level - 1] = true;
    }
    block_log(node);
    tree_release(p);
    return 0;
}

// Take empty nodes out, from the leaf upwards.
static int prune(struct inode *n, struct path *p)
{
    size_t gone[DEEPEST];
    unsigned count = 0;
    for (unsigned i = p->depth; i && !used(p->node[i]); i--) {
        shift(p->node[i - 1], p->at[i - 1], 1, 0);
        p->dirty[i - 1] = true;
        gone[count++] = p->id[i];
        if (p->at[i - 1] == 1)
            mend(p, i - 1);
    }
    if (!used(p->node[0]))
        header(p->node[0], 0, 0, 4);
    tree_release(p);
    int err = 0;
    for (unsigned i = 0; i < count && !err; i++)
        err = ext_free_meta(gone[i]);
    n->ext->sectors -= 8 * count;
    return err;
}

static bool join(struct run *a, struct run b)
{
    if (ends(*a) != b.logical || a->start + a->len != b.start || a->unwritten != b.unwritten ||
        a->len + b.len > 32768u - b.unwritten)
        return false;
    a->len += b.len;
    return true;
}

int tree_put(struct inode *n, size_t logical, const struct run *runs, unsigned count, bool replace)
{
    for (;;) {
        struct path p;
        int err = tree_walk(n, logical, &p);
        if (err)
            return err;
        byte *leaf = p.node[p.depth];
        unsigned at = p.at[p.depth], total = used(leaf);
        // The neighbours may take in what comes.
        unsigned first = at - (replace && at), last = at + 1, filled = 0;
        struct run out[8];
        if (first)
            out[filled++] = tree_run(entry(leaf, first));
        for (unsigned i = 0; i <= count; i++) {
            if (i == count && last > total)
                break;
            struct run r = i < count ? runs[i] : tree_run(entry(leaf, last));
            if (r.len && (!filled || !join(&out[filled - 1], r)))
                out[filled++] = r;
        }
        first += !first;
        unsigned old = (last < total ? last : total) + 1 - first;
        if (total - old + filled > capacity(p.depth)) {
            if (!(err = make_room(n, &p)))
                continue;
            tree_tidy(n, logical); // take back what was added so far
            return err;
        }
        shift(leaf, first, old, filled);
        for (unsigned i = 0; i < filled; i++)
            store(entry(leaf, first + i), out[i]);
        p.dirty[p.depth] = true;
        mend(&p, p.depth);
        err = prune(n, &p);
        // Runs that became one may leave a node with few entries.
        return err || filled >= old ? err : tree_tidy(n, logical);
    }
}

// Move all entries of the right one of two neighbours to the left one. Without
// room for them it returns 0, otherwise the path is released.
static int unite(struct inode *n, struct path *p, unsigned level)
{
    byte *up = p->node[level - 1];
    unsigned at = p->at[level - 1], other = at > 1 ? at - 1 : at + 1;
    size_t id = index_child(entry(up, other));
    byte *beside = id && id < blocks ? block_hold(id, false) : NULL;
    if (!beside || !intact(beside, p->depth - level, FAN)) {
        if (beside)
            block_put(beside, false);
        tree_release(p);
        return -EIO;
    }
    byte *node = p->node[level], *left = other < at ? beside : node, *right = other < at ? node : beside;
    bool fits = used(left) + used(right) <= FAN;
    if (fits) {
        unsigned seam = used(left), skip = 0;
        if (level == p->depth && seam && used(right)) {
            struct run r = tree_run(entry(left, seam));
            if ((skip = join(&r, tree_run(entry(right, 1)))))
                store(entry(left, seam), r);
        }
        memcpy(entry(left, seam + 1), entry(right, 1 + skip), (used(right) - skip) * 12);
        put16(left + 2, seam + used(right) - skip);
        put16(right + 2, 0);
        shift(up, other < at ? at : other, 1, 0);
        p->dirty[level] = p->dirty[level - 1] = true;
        id = other < at ? p->id[level] : id;
    }
    block_done(beside, fits);
    if (!fits)
        return 0;
    tree_release(p);
    n->ext->sectors -= 8;
    int err = ext_free_meta(id);
    return err ? err : 1;
}

int tree_tidy(struct inode *n, size_t logical)
{
    int again;
    do {
        struct path p;
        again = tree_walk(n, logical, &p);
        if (again)
            return again;
        for (unsigned level = p.depth; level && !again; level--)
            if (used(p.node[level]) <= FAN / 2 && used(p.node[level - 1]) > 1)
                again = unite(n, &p, level);
        if (again)
            continue;
        if (p.depth && used(p.node[0]) == 1 && used(p.node[1]) <= 4) {
            // Four entries fit into the inode.
            size_t id = p.id[1];
            memcpy(p.node[0], p.node[1], 60);
            put16(p.node[0] + 4, 4);
            tree_release(&p);
            n->ext->sectors -= 8;
            again = ext_free_meta(id);
            again = again ? again : 1;
        } else
            tree_release(&p);
    } while (again > 0);
    return again;
}
