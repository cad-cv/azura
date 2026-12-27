// One ext4 volume with 4 KiB blocks.
#include "journal.h"
#include <kernel/boot.h>
size_t blocks;
struct ext_spare ext_spare;
unsigned inodes, per_group, inode_size, bpg;
static size_t reserved;
bool ext_writable;
static bool write_features;
static unsigned journal_ino; // zero without a journal

static int unsupported(const char *name)
{
    klog(KERN_ERR, "[ext4] unsupported %s", name);
    return -EINVAL;
}

static int super(bool root)
{
    static unsigned char s[1024];
    if (block_copy(0, 1024, s, sizeof s, 0))
        return -EIO;
    if (half(s + 56) != 0xef53 || word(s + 24) != 2)
        return -EINVAL;
    unsigned compat = word(s + 92), incompat = word(s + 96), ro = word(s + 100);

    static const struct {
        unsigned bit;
        const char *name;
    } reject[] = {
        {1, "compress"}, {8, "journal_dev"}, {0x8000, "inline_data"}, {0x10000, "encrypt"}, {0x20000, "casefold"}};

    for (unsigned i = 0; i < sizeof reject / sizeof reject[0]; i++)
        if (incompat & reject[i].bit)
            return unsupported(reject[i].name);
    if (ro & 0x200)
        return unsupported("bigalloc");
    if (ro & 0x8000)
        return unsupported("verity");
    if (ro & 0x400)
        return unsupported("metadata_csum");
    if (incompat & ~(2u | 16 | 64 | 128 | 512 | (compat & 4)))
        return unsupported("incompat");
    journal_ino = compat & 4 ? word(s + 224) : 0;
    if ((compat & 4) && (!journal_ino || word(s + 228) || journal_ino > word(s)))
        return unsupported("has_journal");
    bool wide = incompat & 128;
    size_t high = wide ? ~0UL : 0;
    blocks = word(s + 4) | ((size_t)word(s + 336) << 32 & high);
    klog(KERN_INFO, "ext4 blocks=%lu features compat=0x%x incompat=0x%x ro=0x%x state=%s", blocks, compat, incompat, ro,
         half(s + 58) == 1 ? "clean" : "dirty");
    if (half(s + 58) != 1)
        klog(KERN_WARN, "[ext4] dirty filesystem%s, run e2fsck", root ? ", keeping read-only root" : "");
    write_features = !(ro & ~0x7bu) && (incompat & 66) == 66;
    bpg = word(s + 32);
    inodes = word(s);
    reserved = word(s + 8) | ((size_t)word(s + 340) << 32 & high);
    ext_spare.blocks = word(s + 12) | ((size_t)word(s + 344) << 32 & high);
    ext_spare.inodes = word(s + 16);
    per_group = word(s + 40);
    inode_size = half(s + 88);
    if (!bpg || bpg > 32768 || !per_group || per_group > 32768 || !blocks || blocks > disk_blocks || inode_size < 128 ||
        inode_size > PAGE_SIZE || PAGE_SIZE % inode_size)
        return -EINVAL;
    group_setup(s);
    if (wide && desc_size < 64)
        return unsupported("64bit"); // no room for the upper halves
    if (desc_size < 32 || desc_size > 1024 || (desc_size & (desc_size - 1)) || bpg % 64 || blocks >> 48)
        return unsupported("group layout");
    // The two ways to grow exclude each other.
    if ((incompat & 16) && (compat & 16))
        return unsupported("meta_bg");
    return 0;
}

void ext_stats(unsigned long *st)
{
    st[0] = 0xef53;
    st[2] = blocks;
    st[3] = ext_spare.blocks;
    st[4] = ext_spare.blocks > reserved ? ext_spare.blocks - reserved : 0;
    st[5] = inodes;
    st[6] = ext_spare.inodes;
    if (!ext_writable)
        st[10] |= 1;
}

size_t ext_sectors(struct inode *n)
{
    return n->ext->sectors;
}

bool ext_born(struct inode *n, long time[2])
{
    memcpy(time, n->ext->born, sizeof n->ext->born);
    return time[0];
}

static int io_error(const char *where)
{
    klog(KERN_ERR, "ext4 I/O or metadata error in %s", where);
    return -EIO;
}

static int read_inode(struct inode *n, unsigned ino)
{
    if (!ino || ino > inodes)
        return io_error(__func__);
    unsigned group = (ino - 1) / per_group;
    size_t pos = (size_t)((ino - 1) % per_group) * inode_size;
    static byte raw[PAGE_SIZE];
    memset(raw, 0, 160);
    byte *desc = group_hold(group);
    if (!desc)
        return io_error(__func__);
    size_t table = group_place(desc, INODE_TABLE) + pos / PAGE_SIZE;
    block_put(desc, false);
    if (table >= blocks || block_copy(table, pos % PAGE_SIZE, raw, inode_size, 15))
        return io_error(__func__);
    unsigned mode = half(raw), type = mode & 0170000;
    size_t size = word(raw + 4) | ((size_t)word(raw + 108) << 32);
    unsigned flags = word(raw + 32);
    bool special = type == FIFO || type == SOCK || type == CHR || type == BLK;
    bool fast = special || (type == LINK && size < 60 && !(flags & 0x80000));
    if ((type != DIR && type != REG && type != LINK && !special) || (type == LINK && size >= PATHLEN) ||
        size > (1UL << 44) || (!fast && !(flags & 0x80000)))
        return -EINVAL;
    struct ext_inode *x = kmalloc(sizeof *x);
    if (!x)
        return -ENOMEM;
    x->flags = flags;
    x->expected = x->window = 0;
    x->deleted = false;
    x->node = n;
    x->entry = NULL;
    x->fast = fast;
    x->sectors = word(raw + 28) | ((size_t)half(raw + 116) << 32);
    if (flags & 0x40000)
        x->sectors *= 8;
    memcpy(x->root, raw + 40, 60);
    n->ext = x;
    n->ino = ino;
    ext_enter(x);
    n->size = size;
    n->mode = mode;
    n->links = half(raw + 26);
    if (type == CHR || type == BLK)
        node_device(n, word(raw + 40) ? word(raw + 40) : word(raw + 44));
    n->uid = half(raw + 2) | half(raw + 120) << 16;
    n->gid = half(raw + 24) | half(raw + 122) << 16;
    const unsigned offsets[] = {8, 16, 12}, extras[] = {140, 136, 132};
    for (unsigned i = 0; i < 3; i++) {
        unsigned extra = half(raw + 128) >= extras[i] + 4 - 128 ? word(raw + extras[i]) : 0;
        n->times[2 * i] = (int32_t)word(raw + offsets[i]) + ((long)(extra & 3) << 32);
        n->times[2 * i + 1] = extra >> 2;
    }
    bool dated = half(raw + 128) >= 24;
    x->born[0] = dated ? (int32_t)word(raw + 144) + ((long)(word(raw + 148) & 3) << 32) : 0;
    x->born[1] = dated ? word(raw + 148) >> 2 : 0;
    return ext_attrs_load(n, raw);
}

struct inode *ext_busy;

int ext_block(struct inode *n, unsigned logical, size_t *out)
{
    struct extent e;
    int err = ext_find(n, logical, &e, NULL, true);
    *out = e.block;
    return err;
}

// A node of the extent tree. Page faults do not hold the disk mutex, so they
// must not park. They get -EAGAIN, with t queued on the read if there is one.
static int tree_node(size_t block, const unsigned char **p, struct task *t, bool park)
{
    struct buffer *b = park ? NULL : buffer_find(block);
    if (!park && !t && (!b || b->io == READING))
        return -EAGAIN;
    int err = buffer_get(park ? NULL : t, block, &b, false, 0);
    if (!err)
        *p = (unsigned char *)b->page;
    return err;
}

int ext_find(struct inode *n, unsigned logical, struct extent *e, struct task *t, bool park)
{
    const unsigned char *p = n->ext->root;
    bool inner = false;
    *e = (struct extent){0, 0, 1};
    unsigned depth = half(p + 6);
    if (depth > 5)
        return io_error(__func__);
    for (;;) {
        unsigned count = half(p + 2);
        if (half(p) != 0xf30a || half(p + 6) != depth || count > half(p + 4) || half(p + 4) > (inner ? 340u : 4u))
            return io_error(__func__);
        // Last entry whose logical start is no greater than the request.
        while (count && word(p + count * 12) > logical)
            count--;
        if (!count)
            return 0;
        p += count * 12;
        if (!depth) {
            unsigned length = half(p + 4), delta = logical - word(p);
            if (length > 32768 || delta >= length)
                return 0;
            size_t start = leaf_start(p);
            if (!start || start + length > blocks)
                return io_error(__func__);
            *e = (struct extent){start + delta, delta, length - delta};
            return 0;
        }
        size_t child = index_child(p);
        if (!child || child >= blocks)
            return io_error(__func__);
        int err = tree_node(child, &p, t, park);
        if (err == -EAGAIN || (err == -ENOMEM && !park))
            return err;
        if (err)
            return io_error(__func__);
        inner = true;
        depth--;
    }
}

int ext_copy(struct inode *n, size_t pos, void *dst, size_t count)
{
    if (pos > n->size || count > n->size - pos)
        return io_error(__func__);
    if (n->ext->fast) {
        memcpy(dst, n->ext->root + pos, count);
        return 0;
    }
    while (count) {
        size_t block, off = pos % PAGE_SIZE, len = PAGE_SIZE - off;
        if (len > count)
            len = count;
        if (ext_block(n, pos / PAGE_SIZE, &block))
            return io_error(__func__);
        if (!block)
            memset(dst, 0, len);
        else if (block_copy(block, off, dst, len, (n->size - pos - 1) / PAGE_SIZE))
            return io_error(__func__);
        count -= len;
        pos += len;
        dst = (char *)dst + len;
    }
    return 0;
}

int ext_inode(struct inode *n, unsigned ino)
{
    return read_inode(n, ino);
}

void ext_drop(struct inode *n)
{
    ext_leave(n->ext);
    kfree(n->ext);
    n->ext = NULL;
}

static int state(unsigned clean)
{
    byte *s = block_hold(0, false);
    if (!s)
        return -EIO;
    if (!clean && (!write_features || half(s + 1024 + 58) != 1)) {
        block_put(s, false);
        return -EROFS;
    }
    // A journal keeps the volume consistent, so only recovery is announced.
    if (journal_ino)
        put32(s + 1024 + 96, (word(s + 1024 + 96) & ~4u) | (clean ? 0 : 4));
    else
        put16(s + 1024 + 58, clean);
    block_put(s, true);
    return cache_sync(NULL);
}

static int load_journal(bool root)
{
    int err = journal_load(journal_ino);
    if (err == -EROFS) {
        write_features = false;
        return 0;
    }
    if (err != 1)
        return err;
    if ((err = super(root)))
        return err;
    // The log is empty now, whatever the logged superblock says.
    byte *s = block_hold(0, false);
    if (!s)
        return -EIO;
    put32(s + 1024 + 96, word(s + 1024 + 96) & ~4u);
    block_put(s, true);
    return cache_sync(NULL);
}

int ext_unmount(void)
{
    group_close();
    if (!disk_blocks)
        journal_abort("the disk is gone");
    if (journal.aborted) {
        journal_forget();
        journal.aborted = false; // the next volume may have no journal
        klog(KERN_WARN, "ext4 unmounted after an error, the next mount replays the journal");
        return 0;
    }
    if (!disk_blocks)
        return 0; // cache_drop forgets the blocks
    if (cache_sync(NULL) || (journal.active && journal_close())) {
        klog(KERN_ERR, "ext4 sync failed");
        return -EIO;
    }
    return ext_writable ? state(1) : 0;
}

// Announce recovery on disk, then start the journal.
static int open_volume(void)
{
    int err = state(0);
    if (!err)
        group_open();
    if (err || !journal_ino)
        return err;
    err = journal_open();
    if (err)
        state(1);
    return err;
}

int ext_remount(bool readonly)
{
    if (ext_writable == !readonly)
        return 0;
    if (readonly && (ext_orphans || (ext_writers && !power_finalizing))) {
        klog(KERN_WARN, "ext4 remount ro busy writers=%u orphans=%u", ext_writers, ext_orphans);
        return -EBUSY;
    }
    // Publish the new mode only after the superblock flush completes.
    if (journal.aborted)
        return -EROFS;
    int err = readonly ? ext_unmount() : open_volume();
    if (!err) {
        ext_writable = !readonly;
        if (ext_writable && journal.active && ext_adopt())
            journal_abort("cannot process deleted inodes");
        klog(KERN_INFO, "ext4 remount %s", readonly ? "ro" : "rw");
    } else {
        klog(err == -EROFS ? KERN_INFO : KERN_ERR, "ext4 remount failed mode=%s error=%d (%s)", readonly ? "ro" : "rw",
             err,
             err != -EROFS    ? "I/O"
             : write_features ? "dirty"
                              : "unsupported features");
    }
    return err;
}

int ext_mount(struct dentry *root, bool readonly)
{
    ext_writable = false;
    int err = super(root == vfs_root);
    if (!err && journal_ino)
        err = load_journal(root == vfs_root);
    if (!err)
        err = read_inode(root->node, 2);
    if (!err && TYPE(root) != DIR)
        return -EINVAL;
    if (!err)
        err = ext_names(root);
    if (err) {
        journal_unload();
        klog(KERN_ERR, "ext4 mount failed error=%d", err);
    }
    if (err || readonly)
        return err;
    err = ext_remount(false);
    // Initial mounts of dirty or read-only feature sets stay readable.
    return err == -EROFS ? 0 : err;
}
