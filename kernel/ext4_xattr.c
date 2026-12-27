// Extended attributes on ext4, behind the inode and in one more block. Every
// change repacks all attributes of the inode.
#include "journal.h"
#include <kernel/boot.h>
#include <kernel/xattr.h>

#define ATTR_MAGIC 0xea020000u
#define ATTR_MAX 256
#define PAD(n) (((n) + 3) & ~3u)

struct attr {
    byte space, len;
    const byte *name, *value;
    unsigned size;
};

// The attributes of one inode, pointing into copies of its tail and block.
static struct {
    struct attr v[ATTR_MAX];
    unsigned count, room; // room: bytes behind the inode, magic included
    size_t block;
    _Alignas(8) byte tail[PAGE_SIZE], page[PAGE_SIZE];
} set;

// Entries grow from first, values are found relative to base.
static int parse(const byte *base, unsigned first, unsigned size, const byte *values)
{
    for (unsigned at = first; at + 4 <= size && word(base + at);) {
        const byte *e = base + at;
        if (at + 16 > size)
            return -EIO;
        unsigned next = at + PAD(16 + e[0]), offset = half(e + 2) + (values - base), bytes = word(e + 8);
        // Values in inodes of their own need a feature that mounts refuse.
        if (next > size || word(e + 4) || bytes > size || (bytes && offset > size - bytes) || set.count == ATTR_MAX)
            return -EIO;
        set.v[set.count++] = (struct attr){e[1], e[0], e + 16, base + offset, bytes};
        at = next;
    }
    return 0;
}

static int load(struct inode *n)
{
    byte *raw = ext_raw(n->ino);
    if (!raw)
        return -EIO;
    unsigned extra = inode_size > 128 ? half(raw + 128) : 0;
    set.count = 0;
    set.block = word(raw + 104) | (size_t)half(raw + 118) << 32;
    set.room = extra && 128 + extra + 8 <= inode_size ? inode_size - 128 - extra : 0;
    memcpy(set.tail, raw + inode_size - set.room, set.room);
    block_put(raw, false);
    int err = set.block >= blocks ? -EIO : 0;
    if (!err && set.room && word(set.tail) == ATTR_MAGIC)
        err = parse(set.tail, 4, set.room, set.tail + 4);
    if (!err && set.block)
        err = block_copy(set.block, 0, set.page, PAGE_SIZE, 0);
    if (!err && set.block)
        err = word(set.page) == ATTR_MAGIC && word(set.page + 8) == 1 ? parse(set.page, 32, PAGE_SIZE, set.page) : -EIO;
    return err;
}

static unsigned cost(const struct attr *a)
{
    return PAD(16 + a->len) + PAD(a->size);
}

// Linux looks for names in a block by this order.
static bool before(const struct attr *a, const struct attr *b)
{
    if (a->space != b->space)
        return a->space < b->space;
    return a->len != b->len ? a->len < b->len : memcmp(a->name, b->name, a->len) < 0;
}

static uint32_t roll(uint32_t hash, unsigned bits, uint32_t add)
{
    return (hash << bits) ^ (hash >> (32 - bits)) ^ add;
}

static uint32_t emit_entry(byte *base, unsigned at, unsigned value, unsigned bias, const struct attr *a)
{
    byte *e = base + at;
    uint32_t hash = 0;
    e[0] = a->len;
    e[1] = a->space;
    put16(e + 2, a->size ? value - bias : 0);
    put32(e + 8, a->size);
    memcpy(e + 16, a->name, a->len);
    memcpy(base + value, a->value, a->size);
    for (unsigned i = 0; i < a->len; i++)
        hash = roll(hash, 5, a->name[i]);
    for (unsigned i = 0; i < a->size; i += 4)
        hash = roll(hash, 16, word(base + value + i));
    put32(e + 12, hash);
    return hash;
}

// Give up one reference to an attribute block. Linux shares equal ones.
static int drop_block(size_t block)
{
    byte *p = block_hold(block, false);
    if (!p)
        return -EIO;
    unsigned refs = word(p + 4);
    if (refs > 1)
        put32(p + 4, refs - 1);
    block_done(p, refs > 1);
    return refs > 1 ? 0 : ext_free_meta(block);
}

// Small attributes go behind the inode, whatever does not fit into a block.
static int store(struct inode *n)
{
    static byte tail[PAGE_SIZE], page[PAGE_SIZE];
    unsigned low = 4, high = set.room, first = 32, last = PAGE_SIZE;
    size_t block = 0;
    uint32_t sum = 0;
    memset(tail, 0, sizeof tail);
    memset(page, 0, sizeof page);
    for (unsigned i = 1; i < set.count; i++)
        for (unsigned j = i; j && before(&set.v[j], &set.v[j - 1]); j--) {
            struct attr swap = set.v[j];
            set.v[j] = set.v[j - 1];
            set.v[j - 1] = swap;
        }
    for (unsigned i = 0; i < set.count; i++) {
        struct attr *a = &set.v[i];
        if (low + cost(a) + 4 <= high) { // four zero bytes end the list
            high -= PAD(a->size);
            emit_entry(tail, low, high, 4, a);
            low += PAD(16 + a->len);
        } else if (first + cost(a) + 4 <= last) {
            last -= PAD(a->size);
            sum = roll(sum, 16, emit_entry(page, first, last, 0, a));
            first += PAD(16 + a->len);
        } else
            return -ENOSPC;
    }
    if (low > 4)
        put32(tail, ATTR_MAGIC);
    bool shared = set.block && word(set.page + 4) > 1;
    if (first > 32) {
        block = set.block;
        if (!block || shared) {
            unsigned count = 1;
            int err = ext_take(false, false, (size_t)((n->ino - 1) / per_group) * bpg, &block, &count);
            if (err)
                return err;
        }
        byte *p = block_hold(block, block != set.block);
        if (!p)
            return -EIO;
        put32(page, ATTR_MAGIC);
        put32(page + 4, 1);
        put32(page + 8, 1);
        put32(page + 12, sum);
        memcpy(p, page, PAGE_SIZE);
        block_log(p);
    }
    if (set.block && set.block != block) {
        int err = drop_block(set.block);
        if (err)
            return err;
    }
    n->ext->sectors += 8 * ((long)!!block - !!set.block);
    byte *raw = ext_raw(n->ino);
    if (!raw)
        return -EIO;
    put32(raw + 104, block);
    put16(raw + 118, block >> 32);
    memcpy(raw + inode_size - set.room, tail, set.room);
    block_log(raw);
    stamp(n, CHANGE);
    return ext_store(n);
}

int ext_attrs_free(unsigned ino)
{
    byte *raw = ext_raw(ino);
    if (!raw)
        return -EIO;
    size_t block = word(raw + 104) | (size_t)half(raw + 118) << 32;
    block_put(raw, false);
    return block ? drop_block(block) : 0;
}

static struct attr *find(unsigned space, const char *name)
{
    for (unsigned i = 0; i < set.count; i++)
        if (set.v[i].space == space && set.v[i].len == length(name) && !memcmp(set.v[i].name, name, set.v[i].len))
            return &set.v[i];
    return NULL;
}

static int change(struct inode *n, unsigned space, const char *name, const byte *value, size_t size, unsigned flags)
{
    int err = load(n);
    if (err)
        return err;
    struct attr *a = find(space, name);
    if (a && (flags & 1))
        return -EEXIST;
    if (!a && (!value || (flags & 2)))
        return -ENODATA;
    if (!value)
        *a = set.v[--set.count];
    else {
        if (!a && set.count == ATTR_MAX)
            return -ENOSPC;
        if (!a)
            a = &set.v[set.count++];
        *a = (struct attr){space, length(name), (const byte *)name, value, size};
    }
    return store(n);
}

int ext_attr_get(struct inode *n, unsigned space, const char *name, byte *to, size_t room)
{
    int err = load(n);
    if (err)
        return err;
    struct attr *found = find(space, name);
    if (!found)
        return -ENODATA;
    if (found->size > room)
        return -E2BIG;
    memcpy(to, found->value, found->size);
    return found->size;
}

int ext_attr_each(struct inode *n, int (*name)(void *, unsigned, const byte *, unsigned), void *arg)
{
    int err = load(n);
    for (unsigned i = 0; i < set.count && !err; i++)
        err = name(arg, set.v[i].space, set.v[i].name, set.v[i].len);
    return err;
}

// value and name must stay valid until the attributes are packed.
int ext_attr_set(struct inode *n, unsigned space, const char *name, const byte *value, size_t size, unsigned flags)
{
    bool again = false;
    int err;
    do {
        if ((err = journal_start()))
            return err;
        err = change(n, space, name, value, size, flags);
    } while (journal_stop(err, &again));
    return err;
}

// raw is the inode as read by the caller. Few inodes have attributes.
int ext_attrs_load(struct inode *n, const byte *raw)
{
    unsigned extra = inode_size > 128 ? half(raw + 128) : 0;
    bool tail = extra && 128 + extra + 8 <= inode_size && word(raw + 128 + extra) == ATTR_MAGIC;
    if (!tail && !word(raw + 104) && !half(raw + 118))
        return 0;
    int err = load(n);
    if (err) {
        // An ACL may be among them, so do not trust the mode.
        klog(KERN_ERR, "[ext4] damaged attributes inode=%u", n->ino);
        return extra_load(n, XA_ACL, NULL, 0);
    }
    for (unsigned i = 0; i < set.count && !err; i++) {
        struct attr *a = &set.v[i];
        if (a->space == XA_ACL || a->space == XA_DEFAULT ||
            (a->space == XA_SECURITY && a->len == 10 && !memcmp(a->name, "capability", 10)))
            err = extra_load(n, a->space, a->value, a->size);
    }
    return err;
}

// Inside the operation that creates n, whose inode on disk is still blank.
int ext_attrs_create(struct inode *n)
{
    static byte lists[2][PAGE_SIZE];
    if (!n->extra || (!n->extra->acl[0] && !n->extra->acl[1]))
        return 0;
    int err = load(n);
    if (err)
        return err;
    for (unsigned i = 0; i < 2; i++)
        if (n->extra->acl[i])
            set.v[set.count++] =
                (struct attr){XA_ACL + i, 0, (const byte *)"", lists[i], acl_export(n->extra->acl[i], lists[i], true)};
    return store(n);
}
