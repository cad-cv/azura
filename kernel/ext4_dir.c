// Linear ext4 directories. ext_create publishes the name last, ext_remove
// leaves an unlinked inode alive while descriptors or mappings reference it.
#include "journal.h"

static byte dirent_type(struct inode *n)
{
    switch (n->mode & 0170000) {
    case DIR: return 2;
    case CHR: return 3;
    case BLK: return 4;
    case FIFO: return 5;
    case SOCK: return 6;
    case LINK: return 7;
    default: return 1;
    }
}

void ext_record(byte *p, unsigned rec, const char *name, struct inode *n)
{
    put32(p, n->ino);
    put16(p + 4, rec);
    p[6] = length(name);
    p[7] = dirent_type(n);
    memcpy(p + 8, name, p[6]);
}

static byte *read_dir(struct inode *dir, unsigned i)
{
    size_t id;
    if (ext_block(dir, i, &id) || !id)
        return NULL;
    return block_hold(id, false);
}

// dx leaves are already linear. Root index records occupy the slack
// after "..", and interior nodes are full-length unused records.
static int linear(struct inode *dir)
{
    if (!(dir->ext->flags & 0x1000))
        return 0;
    byte *p = read_dir(dir, 0);
    if (!p)
        return -EIO;
    memset(p + 24, 0, PAGE_SIZE - 24);
    block_log(p);
    dir->ext->flags &= ~0x1000;
    return ext_store(dir);
}

static int add(struct inode *dir, const char *name, struct inode *n)
{
    int err = linear(dir);
    if (err)
        return err;
    unsigned need = (length(name) + 11) & ~3, pages = dir->size / PAGE_SIZE;
    for (unsigned i = 0; i < pages; i++) {
        byte *page = read_dir(dir, i);
        if (!page)
            return -EIO;
        for (unsigned off = 0; off < PAGE_SIZE;) {
            byte *p = page + off;
            unsigned rec = half(p + 4), used = word(p) ? (p[6] + 11) & ~3 : 0;
            if (rec >= used + need) {
                if (used)
                    put16(p + 4, used);
                ext_record(p + used, rec - used, name, n);
                block_log(page);
                return 0;
            }
            off += rec;
        }
        block_put(page, false);
    }
    byte *page;
    err = ext_page(dir, pages, &page);
    if (err)
        return err;
    ext_record(page, PAGE_SIZE, name, n);
    block_log(page);
    dir->size += PAGE_SIZE;
    return 0;
}

static byte *find_name(struct inode *dir, const char *name)
{
    unsigned len = length(name);
    for (unsigned i = 0; i < dir->size / PAGE_SIZE; i++) {
        byte *page = read_dir(dir, i);
        if (!page)
            return NULL;
        for (unsigned off = 0; off < PAGE_SIZE;) {
            byte *p = page + off;
            if (word(p) && p[6] == len) {
                unsigned j = 0;
                while (j < len && p[8 + j] == (byte)name[j])
                    j++;
                if (j == len)
                    return p;
            }
            off += half(p + 4);
        }
        block_put(page, false);
    }
    return NULL;
}

static int touch_dir(struct inode *dir, int delta)
{
    dir->links += delta;
    stamp(dir, CHANGE | MODIFY);
    return ext_store(dir);
}

// Clear the place of a new inode on the disk for ext_image.
void ext_newborn(byte *raw, struct inode *n)
{
    struct ext_inode *x = n->ext;
    memset(raw, 0, inode_size);
    if (inode_size >= 160) {
        put16(raw + 128, 32);
        memcpy(x->born, n->times + 4, sizeof x->born);
        put32(raw + 144, x->born[0]);
        put32(raw + 148, x->born[1] << 2 | (((x->born[0] - (int32_t)x->born[0]) >> 32) & 3));
    }
}

static int make_inode(struct inode *n, struct inode *parent, const char *target)
{
    struct ext_inode *x = kmalloc(sizeof *x);
    if (!x)
        return -ENOMEM;
    bool dir = (n->mode & 0170000) == DIR;
    unsigned count = 1;
    size_t ino;
    int err = ext_take(true, dir, parent->ino - 1, &ino, &count);
    if (err) {
        kfree(x);
        return err;
    }
    n->ino = ino;
    n->ext = x;
    *x = (struct ext_inode){.node = n, .flags = 0x80000};
    ext_enter(x);
    byte *raw = ext_raw(n->ino);
    if (!raw)
        return -EIO;
    ext_newborn(raw, n);
    block_log(raw);
    if (target)
        n->size = length(target);
    if (target && n->size < 60) {
        x->fast = true;
        x->flags = 0;
        memcpy(x->root, target, n->size);
        return 0;
    }
    if (!dir && !target && (n->mode & 0170000) != REG) {
        // Device numbers of eight bits have their own old place.
        unsigned major = n->rdev >> 8 & 0xfff, minor = (n->rdev & 0xff) | (n->rdev >> 12 & 0xfff00);
        x->fast = true;
        x->flags = 0;
        if (major < 256 && minor < 256)
            put32(x->root, major << 8 | minor);
        else
            put32(x->root + 4, n->rdev);
        return 0;
    }
    put16(x->root, 0xf30a);
    put16(x->root + 4, 4);
    if (dir || target) {
        byte *p;
        err = ext_page(n, 0, &p);
        if (err)
            return err;
        if (dir) {
            ext_record(p, 12, ".", n);
            ext_record(p + 12, PAGE_SIZE - 12, "..", parent);
            n->size = PAGE_SIZE;
        } else
            memcpy(p, target, n->size);
        block_log(p);
    }
    return 0;
}

static int create_inode(struct dentry *d, const char *target)
{
    struct inode *parent = d->parent->node, *n = d->node;
    bool fresh = !n->ext;
    if (d->parent->removed)
        return -ENOENT;
    if (!fresh && n->links >= 65000)
        return -EMLINK;
    int err = fresh ? make_inode(n, parent, target) : 0;
    bool blank = !err && fresh;
    if (blank)
        err = ext_attrs_create(n);
    if (!err)
        err = add(parent, d->name, n);
    if (err) {
        // Take everything back, so that the caller may try again.
        if (fresh && n->ext) {
            ext_trim(n, 0);
            if (blank)
                ext_attrs_free(n->ino);
            ext_free(true, TYPE(d) == DIR, n->ino, 1);
            ext_drop(n);
            n->size = 0;
        }
        return err;
    }
    n->links += TYPE(d) == DIR ? 2 : 1;
    stamp(n, CHANGE);
    err = ext_store(n);
    return err ? err : touch_dir(parent, TYPE(d) == DIR);
}

static int drop_link(struct dentry *d)
{
    struct inode *n = d->node;
    n->links -= TYPE(d) == DIR ? 2 : 1;
    stamp(n, CHANGE);
    int err = ext_store(n);
    return err || n->links ? err : ext_orphan(n);
}

static int remove_name(struct dentry *d)
{
    struct inode *parent = d->parent->node;
    if (!d->node->ext->fast && half(d->node->ext->root + 6) > 2)
        return -EOPNOTSUPP;
    int err = linear(parent);
    if (err)
        return err;
    byte *p = find_name(parent, d->name);
    if (!p)
        return -EIO;
    put32(p, 0);
    block_log(p);
    err = drop_link(d);
    return err ? err : touch_dir(parent, -(TYPE(d) == DIR));
}

// Reserve the destination before consuming the source. In-place replacement
// also works when no directory slot or free block remains.
static int rename_entry(struct dentry *from, struct dentry *to, struct dentry *parent, const char *name)
{
    struct inode *src = from->parent->node, *dst = parent->node;
    bool dir = TYPE(from) == DIR, moved = dir && src != dst;
    if (parent->removed)
        return -ENOENT;
    if (to && !to->node->ext->fast && half(to->node->ext->root + 6) > 2)
        return -EOPNOTSUPP;
    int err = linear(src);
    if (!err)
        err = linear(dst);
    if (!err && moved)
        err = linear(from->node);
    if (err)
        return err;
    byte *old = find_name(src, from->name);
    byte *target = to ? find_name(dst, name) : NULL;
    byte *up = moved ? find_name(from->node, "..") : NULL;
    if (!old || (to && !target) || (moved && !up))
        err = -EIO;
    else if (!to)
        err = add(dst, name, from->node);
    if (!err) {
        if (target)
            ext_record(target, half(target + 4), name, from->node);
        if (up)
            put32(up, dst->ino);
        put32(old, 0);
    }
    if (old)
        block_done(old, !err);
    if (target)
        block_done(target, !err);
    if (up)
        block_done(up, !err);
    if (err)
        return err;
    if (to && (err = drop_link(to)))
        return err;
    stamp(from->node, CHANGE);
    err = ext_store(from->node);
    if (!err)
        err = touch_dir(src, -moved);
    return err ? err : touch_dir(dst, moved - (to && dir));
}

static int swap_entries(struct dentry *a, struct dentry *b)
{
    struct inode *x = a->node, *y = b->node, *home = a->parent->node, *other = b->parent->node;
    bool moved = home != other, down = moved && TYPE(a) == DIR, up = moved && TYPE(b) == DIR;
    struct inode *dirs[] = {home, other, down ? x : NULL, up ? y : NULL};
    byte *at[4] = {NULL};
    int err = 0;
    for (unsigned i = 0; i < 4 && !err; i++)
        if (dirs[i])
            err = linear(dirs[i]);
    if (err)
        return err;
    const char *names[] = {a->name, b->name, "..", ".."};
    for (unsigned i = 0; i < 4; i++)
        if (dirs[i] && !(at[i] = find_name(dirs[i], names[i])))
            err = -EIO;
    if (!err) {
        put32(at[0], y->ino);
        at[0][7] = dirent_type(y);
        put32(at[1], x->ino);
        at[1][7] = dirent_type(x);
        if (down)
            put32(at[2], other->ino);
        if (up)
            put32(at[3], home->ino);
    }
    for (unsigned i = 0; i < 4; i++)
        if (at[i])
            block_done(at[i], !err);
    if (err)
        return err;
    stamp(x, CHANGE);
    stamp(y, CHANGE);
    if ((err = ext_store(x)) || (err = ext_store(y)) || (err = touch_dir(home, up - down)))
        return err;
    return moved ? touch_dir(other, down - up) : 0;
}

int ext_create(struct dentry *d, const char *target)
{
    bool again = false;
    int err;
    do {
        if ((err = journal_start()))
            return err;
        err = create_inode(d, target);
    } while (journal_stop(err, &again));
    if (!err && TYPE(d) == DIR)
        ext_loaded(d);
    return err;
}

int ext_remove(struct dentry *d)
{
    int err = journal_start();
    if (err)
        return err;
    err = remove_name(d);
    journal_stop(err, &(bool){true});
    return err;
}

int ext_rename(struct dentry *from, struct dentry *to, struct dentry *parent, const char *name)
{
    bool again = false;
    int err;
    do {
        if ((err = journal_start()))
            return err;
        err = rename_entry(from, to, parent, name);
    } while (journal_stop(err, &again));
    return err;
}

int ext_swap(struct dentry *a, struct dentry *b)
{
    int err = journal_start();
    if (err)
        return err;
    err = swap_entries(a, b);
    journal_stop(err, &(bool){true});
    return err;
}
