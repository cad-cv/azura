// ext_create_shared and ext_remove_shared: a small file and its name on ext4,
// made or removed by a sharer of the kernel lock that holds the lock of the
// directory. Both check everything first. All blocks they change belong to the
// running transaction, which cannot commit before the share ends, so a crash
// finds all of the change or nothing and no orphan entry is needed.
#include "ext4_share.h"
#include "lot.h"
#include <kernel/boot.h>
#include <kernel/smp.h>

#define MOST 64 // blocks of a file that is removed here

// Block i of a directory. One with an index is for the ordinary path.
static struct buffer *leaf(struct inode *dir, unsigned i)
{
    struct extent e;
    return extent_fast(dir, i, &e) && e.block ? buffer_ready(e.block) : NULL;
}

static unsigned record_size(unsigned len)
{
    return (len + 11) & ~3u;
}

// First record with room for one more, or the one that has this name.
static struct buffer *search(struct inode *dir, const char *name, bool room, byte **at)
{
    unsigned len = length(name);
    for (unsigned i = 0; i < dir->size / PAGE_SIZE; i++) {
        struct buffer *b = leaf(dir, i);
        if (!b)
            return NULL;
        for (unsigned off = 0, rec; off < PAGE_SIZE; off += rec) {
            byte *p = (byte *)b->page + off;
            rec = half(p + 4);
            if (rec < 8 || rec % 4 || rec > PAGE_SIZE - off)
                return NULL;
            *at = p;
            if (room ? rec >= (word(p) ? record_size(p[6]) : 0) + record_size(len)
                     : word(p) && p[6] == len && !memcmp(p + 8, name, len))
                return b;
        }
    }
    return NULL;
}

// The directory changed in memory and in its block, now the inode follows.
static void touched(struct inode *dir, struct buffer *entries, struct buffer *row, byte *raw)
{
    journal_add(entries);
    inode_edit(dir);
    stamp(dir, CHANGE | MODIFY);
    inode_done(dir);
    ext_image(raw, dir);
    journal_add(row);
}

static bool plain(struct inode *dir)
{
    return ext_writable && !(dir->ext->flags & 0x1000) && !dir->ext->fast && journal_shared();
}

bool ext_create_shared(struct inode *dir, struct inode *n, struct ext_inode *x, const char *name)
{
    struct buffer *entries, *home, *row;
    byte *p, *up, *raw;
    if (!plain(dir) || !ext_enter_room() || !(entries = search(dir, name, true, &p)) ||
        !(home = ext_row(dir->ino, &up)))
        return false;
    unsigned ino = ext_take_inode(dir->ino, &row, &raw);
    if (!ino)
        return false;
    // From here on nothing can fail.
    n->ino = ino;
    n->ext = x;
    n->links = 1;
    *x = (struct ext_inode){.node = n, .flags = 0x80000};
    put16(x->root, 0xf30a);
    put16(x->root + 4, 4);
    ext_newborn(raw, n);
    ext_image(raw, n);
    journal_add(row);
    unsigned rec = half(p + 4), used = word(p) ? record_size(p[6]) : 0;
    if (used)
        put16(p + 4, used);
    ext_record(p + used, rec - used, name, n);
    touched(dir, entries, home, up);
    lot_name(x);
    return true;
}

bool ext_remove_shared(struct inode *dir, struct inode *n, const char *name)
{
    struct buffer *entries, *home, *row;
    struct ext_inode *x = n->ext;
    byte *p, *up, *raw;
    unsigned runs = half(x->root + 2), total = 0;
    if (!plain(dir) || x->fast || x->deleted || half(x->root) != 0xf30a || half(x->root + 6) || runs > 4 ||
        !(entries = search(dir, name, false, &p)) || word(p) != n->ino || !(home = ext_row(dir->ino, &up)) ||
        !(row = ext_row(n->ino, &raw)) || word(raw + 104) || half(raw + 118) || !lot_mine(x) ||
        !ext_freeable_inode(n->ino))
        return false; // a block of attributes counts as well

    struct {
        size_t start;
        unsigned len;
    } run[4];

    for (unsigned i = 0; i < runs; i++) {
        const byte *e = x->root + (i + 1) * 12;
        run[i].start = leaf_start(e);
        run[i].len = half(e + 4) > 32768 ? half(e + 4) - 32768 : half(e + 4);
        if (!run[i].len || (total += run[i].len) > MOST || !ext_freeable_blocks(run[i].start, run[i].len) ||
            !cache_mine(run[i].start, run[i].len))
            return false;
    }
    // From here on nothing can fail.
    put32(p, 0);
    touched(dir, entries, home, up);
    for (unsigned i = 0; i < runs; i++)
        ext_free_blocks(run[i].start, run[i].len);
    // Clear it before somebody else can get the number.
    memset(raw, 0, inode_size);
    journal_add(row);
    ext_free_inode(n->ino);
    ext_leave(x);
    return true;
}
