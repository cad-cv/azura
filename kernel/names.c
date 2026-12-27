// Names in memory: struct dentry, its references, and the table that finds one
// by directory and name. attach and detach change a directory, create makes a
// new entry with or without an inode, release drops both.
#include <kernel/disk.h>
#include <kernel/mount.h>
#include <kernel/xattr.h>
#include <kernel/notify.h>
#include <kernel/ref.h>
#include <kernel/share.h>
#include <kernel/smp.h>

void retain(struct dentry *d)
{
    if (d)
        ref_get(&d->refs);
}

// The directory owns a name, so somebody who only found it there may come too
// late. Whoever removes one as a sharer sets removed, looks at refs next and
// takes removed back unless it is the only owner. Here the order is the other
// way round, and with a full fence on both sides one of them sees the other.
// The memory stays until this share ends, see retire.
bool dentry_grab(struct dentry *d)
{
    __atomic_fetch_add(&d->refs, 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&d->removed, __ATOMIC_RELAXED))
        return true;
    __atomic_fetch_sub(&d->refs, 1, __ATOMIC_RELEASE);
    return false;
}

static void release_late(void *d) { release(d); }

void release(struct dentry *d)
{
    while (d && ref_drop(&d->refs)) {
        if (!cpu_exclusive()) { // more may hang on it than a sharer can take apart
            share_later(release_late, d);
            return;
        }
        struct dentry *parent = d->parent;
        if (!--d->node->refs) {
            notify_gone(d->node);
            if (d->node->ext)
                ext_release(d->node);
            else {
                if (d->node->device != RAMFB && d->node->device != VDA)
                    resize(d->node, 0);
                extra_free(d->node);
                if (d->node->sb && d->node->sb->kind == NSFS) {
                    struct ns *ns = (struct ns *)d->node->arg;
                    ns->file = NULL;
                    ns_put(ns);
                }
                kfree(d->node);
            }
        }
        kfree(d);
        d = parent;
    }
}

// Attached names hashed with their directory. Procfs entries never enter. A
// sharer that changes a chain holds the lock of its bucket, buckets share PARTS
// locks. Lookups take none: an entry is complete before a release store makes
// it visible, and one that was taken out leads on to the rest of its chain
// until nobody can look at it any more, see retire.
#define PARTS 64
static struct dentry *few[8192], **names = few;
static size_t name_slots = 8192;
static struct part { struct spin lock; unsigned count; } __attribute__((aligned(64))) parts[PARTS];

static unsigned name_hash(struct dentry *parent, const char *name)
{
    unsigned h = (uintptr_t)parent >> 4;
    while (*name)
        h = (h ^ (unsigned char)*name++) * 16777619;
    return h ^ h >> 15;
}

struct dentry *names_find(struct dentry *parent, const char *name)
{
    unsigned hash = name_hash(parent, name);
    struct dentry *d = __atomic_load_n(&names[hash % name_slots], __ATOMIC_ACQUIRE);
    while (d && (d->hash != hash || d->parent != parent || !same(d->name, name)))
        d = __atomic_load_n(&d->hash_next, __ATOMIC_ACQUIRE);
    return d;
}

static struct part *part_of(unsigned hash) { return &parts[hash % PARTS]; }

static bool crowded(struct part *p) { return p->count >= name_slots / PARTS * 8; }

// Only the holder of the kernel lock can make the table larger.
bool names_room(struct dentry *parent, const char *name)
{
    return !crowded(part_of(name_hash(parent, name)));
}

static void more_names(void)
{
    size_t slots = name_slots * 4;
    uintptr_t pa = alloc_pages(slots * sizeof *names / PAGE_SIZE);
    if (!pa)
        return;
    struct dentry **table = memset(direct(pa), 0, slots * sizeof *names);
    for (size_t i = 0; i < name_slots; i++)
        for (struct dentry *d = names[i], *next; d; d = next) {
            next = d->hash_next;
            d->hash_next = table[d->hash % slots];
            table[d->hash % slots] = d;
        }
    if (names != few)
        free_pages(physical(names), name_slots * sizeof *names / PAGE_SIZE);
    names = table;
    name_slots = slots;
}

// A sharer holds the lock of the directory.
void attach(struct dentry *d, struct dentry *parent, const char *name)
{
    retain(parent);
    release(d->parent);
    d->parent = parent;
    memcpy(d->name, name, length(name) + 1);
    // New children precede older entries. Never reuse a deleted cursor.
    d->cookie = parent->newest = (parent->newest ? parent->newest : INT64_MAX) - 1;
    d->next = parent->children;
    d->back = &parent->children;
    if (d->next)
        d->next->back = &d->next;
    d->removed = false;
    d->hash = name_hash(parent, name);
    if (!parent->node->ext) {
        d->node->links++;
        stamp(parent->node, MODIFY | CHANGE);
        stamp(d->node, CHANGE);
    }
    __atomic_store_n(&parent->children, d, __ATOMIC_RELEASE);
    struct part *p = part_of(d->hash);
    if (cpu_exclusive() && crowded(p))
        more_names();
    spin_lock(&p->lock, RANK_NAMES);
    p->count++;
    struct dentry **head = &names[d->hash % name_slots];
    d->hash_next = *head;
    __atomic_store_n(head, d, __ATOMIC_RELEASE);
    spin_unlock(&p->lock);
}

void detach(struct dentry *d)
{
    __atomic_store_n(d->back, d->next, __ATOMIC_RELEASE);
    if (d->next)
        d->next->back = d->back;
    struct part *q = part_of(d->hash);
    spin_lock(&q->lock, RANK_NAMES);
    q->count--;
    struct dentry **p = &names[d->hash % name_slots];
    while (*p != d)
        p = &(*p)->hash_next;
    __atomic_store_n(p, d->hash_next, __ATOMIC_RELEASE);
    spin_unlock(&q->lock);
    __atomic_store_n(&d->removed, true, __ATOMIC_RELAXED);
    if (d->parent->node->ext)
        return;
    d->node->links--;
    stamp(d->parent->node, MODIFY | CHANGE);
    stamp(d->node, CHANGE);
}

// For inodes that are only in memory.
unsigned node_number(void)
{
    static unsigned serial;
    return cpu_alone() ? ++serial : __atomic_add_fetch(&serial, 1, __ATOMIC_RELAXED);
}

struct dentry *create(struct dentry *parent, const char *name, unsigned mode,
                      struct inode *node)
{
    struct dentry *d = kmalloc(sizeof *d);
    if (!d)
        return NULL;
    if (!node) {
        node = kmalloc(sizeof *node);
        if (!node) {
            kfree(d);
            return NULL;
        }
        *node = (struct inode){
            .ino = node_number(), .mode = mode, .sb = parent ? parent->node->sb : NULL};
    }
    *d = (struct dentry){.node = node, .refs = 1};
    if (!node->refs)
        stamp(node, ACCESS | MODIFY | CHANGE);
    node->refs++;
    if (parent)
        attach(d, parent, name);
    else
        node->links = 1;
    return d;
}
