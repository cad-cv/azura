// Names and inodes of the mounted ext4 volume that are in memory. ext_names
// reads a directory when somebody first looks into it, ext_known finds an inode
// by its number, so that hard links share one, and ext_forget drops directories
// without a recent visit once there are many names.
#include "ext4.h"
#include "lot.h"
#include <kernel/boot.h>
#include <kernel/mount.h>
#include <kernel/smp.h>

static struct ext_inode *small[1024], **known = small;
static size_t slots = 1024, count; // buckets and inodes of known
static struct ext_inode *loaded, *hand; // directories with their names, next to look at
static size_t limit, due; // inodes to keep, and when to drop some
bool ext_crowded; // it is time for ext_forget

static void rehash(struct ext_inode **table, size_t more)
{
    memset(table, 0, more * sizeof *table);
    for (size_t i = 0; i < slots; i++)
        for (struct ext_inode *x = known[i], *next; x; x = next) {
            next = x->peer;
            x->peer = table[x->node->ino % more];
            table[x->node->ino % more] = x;
        }
    if (known != small)
        free_pages(physical(known), slots * sizeof *known / PAGE_SIZE);
    known = table;
    slots = more;
}

// Sharers of the kernel lock enter and leave under this one. Lookups, a larger
// table and what drops names are for the holder of the kernel lock.
static struct spin known_lock __attribute__((aligned(64)));

bool ext_enter_room(void)
{
    return limit && count < slots * 8 && count < due;
}

void ext_enter(struct ext_inode *x)
{
    spin_lock(&known_lock, RANK_NAMES);
    if (++count > slots * 8 && cpu_exclusive()) {
        // Without the memory, the lists just get longer.
        uintptr_t pa = alloc_pages(slots * 4 * sizeof *known / PAGE_SIZE);
        if (pa)
            rehash(direct(pa), slots * 4);
    }
    if (!limit) {
        // About an eighth of the free memory, at 1100 bytes for a name.
        limit = free_page_count() / 2;
        due = limit = limit < 32768 ? 32768 : limit;
    }
    if (ext_crowded != (count > due))
        ext_crowded = count > due;
    x->peer = known[x->node->ino % slots];
    known[x->node->ino % slots] = x;
    __atomic_store_n(&x->lot, 0, __ATOMIC_RELEASE); // from now on ext_leave finds it here
    spin_unlock(&known_lock);
}

struct inode *ext_known(unsigned ino)
{
    struct ext_inode *x = known[ino % slots];
    while (x && x->node->ino != ino)
        x = x->peer;
    return x ? x->node : NULL;
}

static void unload(struct ext_inode *x)
{
    if (!x->entry)
        return;
    if (hand == x)
        hand = x->after;
    if (x->after)
        x->after->back = x->back;
    *x->back = x->after;
    x->entry = NULL;
}

// The inode goes away, or its number no longer finds it.
void ext_leave(struct ext_inode *x)
{
    if (x->lot) {
        lot_forget(x);
        return;
    }
    spin_lock(&known_lock, RANK_NAMES);
    struct ext_inode **p = &known[x->node->ino % slots];
    while (*p && *p != x)
        p = &(*p)->peer;
    if (*p) {
        *p = x->peer;
        if (--count < 1024 && known != small && cpu_exclusive())
            rehash(small, 1024);
    }
    spin_unlock(&known_lock);
    unload(x);
}

// All names of d are in memory from now on, a new directory has none.
void ext_loaded(struct dentry *d)
{
    struct ext_inode *x = d->node->ext;
    x->entry = d;
    x->hot = true;
    x->after = loaded;
    x->back = &loaded;
    if (loaded)
        loaded->back = &x->after;
    loaded = x;
}

static int add(struct dentry *dir, unsigned ino, const char *name)
{
    struct inode *n = ext_known(ino);
    if (n && (n->mode & 0170000) == DIR)
        return -EIO;
    struct dentry *d = create(dir, name, 0, n);
    if (!d)
        return -ENOMEM;
    return n ? 0 : ext_inode(d->node, ino);
}

static int read_names(struct dentry *dir)
{
    static unsigned char data[PAGE_SIZE];
    // dx root hides its payload in "..", interior nodes use inode zero.
    for (size_t pos = 0; pos < dir->node->size; pos += PAGE_SIZE) {
        if (ext_copy(dir->node, pos, data, PAGE_SIZE))
            return -EIO;
        for (unsigned i = 0; i < PAGE_SIZE;) {
            if (PAGE_SIZE - i < 8)
                return -EIO;
            unsigned char *p = data + i;
            unsigned ino = word(p), rec = half(p + 4), len = p[6];
            if (rec < 8 + len || rec % 4 || rec > PAGE_SIZE - i)
                return -EIO;
            i += rec;
            if (!ino)
                continue;
            char name[256];
            memcpy(name, p + 8, len);
            name[len] = 0;
            if (!len || length(name) != len)
                return -EIO;
            if (same(name, ".") || same(name, ".."))
                continue;
            int err = add(dir, ino, name);
            if (err)
                return err;
        }
    }
    return 0;
}

static void drop_names(struct dentry *dir)
{
    while (dir->children) {
        struct dentry *d = dir->children;
        detach(d);
        release(d);
    }
}

// Make the names in d complete. The caller holds the disk mutex, or no task
// runs yet. After an error none are there, and the next lookup tries again.
int ext_names(struct dentry *d)
{
    struct ext_inode *x = d->node->ext;
    if (!x || TYPE(d) != DIR)
        return 0;
    x->hot = true;
    if (x->entry)
        return 0;
    retain(d);
    int err = read_names(d);
    if (err) {
        drop_names(d);
        klog(KERN_ERR, "[ext4] cannot read directory inode=%u error=%d", d->node->ino, err);
    } else
        ext_loaded(d);
    release(d);
    return err;
}

// For lookups that must not wait.
bool ext_ready(struct dentry *d)
{
    struct ext_inode *x = d->node->ext;
    if (!x)
        return true;
    if (!x->hot)
        x->hot = true;
    return x->entry;
}

// Nobody but the directory itself needs these names, and an open directory
// needs the places of its own.
static bool idle(struct dentry *dir)
{
    if (mounted(dir) || dir->removed || dir->mounts || dir->node->marks)
        return false;
    unsigned refs = 1;
    for (struct dentry *d = dir->children; d; d = d->next, refs++) {
        struct inode *n = d->node;
        if (d->refs != 1 || d->mounts || n->marks || n->maps || n->writers || n->swap || n->pinned)
            return false;
    }
    return dir->refs == refs;
}

// Takes the names of a directory out if nobody uses them.
static bool drop(struct ext_inode *x)
{
    if (!x->entry->children || !idle(x->entry))
        return false;
    drop_names(x->entry);
    unload(x);
    return true;
}

// Bring the number of inodes in memory down, a part at a time. A directory
// that had a visit since the last round stays, and one goes after those inside
// it. Runs where no caller holds on to a borrowed name.
void ext_forget(void)
{
    static bool some = true; // this round changed anything, or none began
    size_t low = count > 8192 ? count - 8192 : 0;
    for (unsigned seen = 0; count > limit / 4 * 3; seen++) {
        if (count < low || seen == 8192)
            return; // go on in the next call
        if (!hand) {
            if (!some) {
                // All the rest is in use. Do not search again soon.
                due = count + limit / 8;
                ext_crowded = false;
                some = true;
                return;
            }
            some = false;
            hand = loaded;
            continue;
        }
        struct ext_inode *x = hand;
        hand = x->after;
        if (x->hot || drop(x))
            some = true;
        x->hot = false;
    }
    due = limit;
    ext_crowded = false;
}

// The same for everything at once, whether it had a visit or not.
void ext_forget_all(void)
{
    bool some = true;
    while (some) {
        some = false;
        for (hand = loaded; hand;) {
            struct ext_inode *x = hand;
            hand = x->after;
            some |= drop(x);
        }
    }
}
