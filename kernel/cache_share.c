// The block cache for sharers of the kernel lock. New blocks and those of
// deleted files stay with the CPU as far as possible, see lot.h. cache_lock
// covers the queues and sets of kernel/cache.c, a lock for every few buckets
// the hash table. The holder of the kernel lock finds nothing in a lot.
#include "lot.h"
#include "slotmap.h"
#include <kernel/mm.h>
#include <kernel/smp.h>

#define PARTS 256

static struct part {
    struct spin lock;
} __attribute__((aligned(64))) parts[PARTS];

// By the cache line of the bucket, which is the same for whole chains and mostly
// for eight blocks in a row.
static struct spin *part(size_t block)
{
    return &parts[(uintptr_t)cache_bucket(block) / 64 % PARTS].lock;
}

// A hit is right without a lock, see buffer_find: the slot is linked with release
// after it got its block, and the walk loads with acquire. Only a miss may come
// from a slot that left the chain, which none does while its lock is held.
struct buffer *buffer_sure(size_t block)
{
    struct buffer *b = buffer_find(block);
    if (b)
        return b;
    struct spin *l = part(block);
    spin_lock(l, RANK_BUCKET);
    b = buffer_find(block);
    spin_unlock(l);
    return b;
}

void cache_unlink(struct buffer *b)
{
    struct spin *l = part(b->block);
    spin_lock(l, RANK_BUCKET);
    struct buffer **p = cache_bucket(b->block);
    while (*p != b)
        p = &(*p)->next;
    __atomic_store_n(p, b->next, __ATOMIC_RELEASE);
    spin_unlock(l);
}

// Dirty, but in no queue: in the lot of some CPU, at the place in older. For
// others the answer is only sure while they hold cache_lock.
static bool fresh(struct buffer *b)
{
    return b->dirty && b->queue == CLEAN;
}

static bool mine(struct lot *l, struct buffer *b)
{
    unsigned at = b->older;
    return at < l->fresh_count && l->fresh[at] == b;
}

// Give it what buffer_mark and claim do otherwise.
static void settle(struct lot *l)
{
    while (l->fresh_count) {
        struct buffer *b = l->fresh[--l->fresh_count];
        cache_joined(b->slot);
        b->dirty = false;
        buffer_mark(b);
    }
}

static void give_back(struct lot *l)
{
    while (l->spares) {
        struct buffer *b = l->spare[--l->spares];
        if (b->page)
            free_pages(physical(b->page), 1);
        cache_vacate(b);
    }
}

void cache_fold(struct lot *l)
{
    settle(l);
    give_back(l);
}

bool cache_stock(struct buffer **v, unsigned count)
{
    struct lot *l = lot_own();
    if (l->spares < count) {
        if (cache_tight())
            return false;
        unsigned want = count - l->spares + 4;
        spin_lock(&cache_lock, RANK_CACHE);
        for (struct buffer *b; want-- && l->spares < LOT_SPARES && (b = cache_empty_slot());)
            l->spare[l->spares++] = b;
        spin_unlock(&cache_lock);
        if (l->spares < count)
            return false;
    }
    for (unsigned i = 0; i < count; i++) {
        struct buffer *b = v[i] = l->spare[--l->spares];
        if (b->page)
            continue;
        uintptr_t pa = alloc_pages(1);
        if (!pa) {
            cache_unstock(v, i + 1);
            return false;
        }
        b->page = direct(pa);
    }
    return true;
}

void cache_unstock(struct buffer **v, unsigned count)
{
    struct lot *l = lot_own();
    for (unsigned i = 0; i < count; i++) {
        v[i]->block = NOWHERE;
        if (l->spares == LOT_SPARES) {
            spin_lock(&cache_lock, RANK_CACHE);
            give_back(l);
            spin_unlock(&cache_lock);
        }
        l->spare[l->spares++] = v[i];
    }
}

// Nobody needs the contents of a block of a file that is gone, or of one that
// became free since.
static bool dead(struct buffer *b)
{
    buffer_discard(b);
    return !b->dirty && !b->tid && !b->ckpt && !b->io && !b->mapped && !b->failed && page_refs(physical(b->page)) == 1;
}

// Take what the last file left there out.
static bool outdated(size_t block)
{
    spin_lock(&cache_lock, RANK_CACHE);
    struct buffer *b = buffer_find(block);
    bool ok = !b || (!fresh(b) && dead(b));
    if (b && ok)
        cache_remove(b);
    spin_unlock(&cache_lock);
    return ok;
}

// The caller owns these blocks of the volume, and no file says yet that it has
// them, so nobody else looks for them before their contents are ready.
bool cache_place(struct buffer **v, unsigned count)
{
    struct lot *l = lot_own();
    if (l->fresh_count + count > LOT_FRESH) {
        spin_lock(&cache_lock, RANK_CACHE);
        settle(l);
        spin_unlock(&cache_lock);
    }
    for (unsigned i = 0; i < count; i++) {
        struct buffer *b = v[i];
        struct spin *lock = part(b->block);
        spin_lock(lock, RANK_BUCKET);
        if (buffer_find(b->block)) {
            spin_unlock(lock);
            if (outdated(b->block)) {
                i--;
                continue;
            }
            while (i--) {
                cache_unlink(v[i]);
                page_cached(physical(v[i]->page), false);
                l->fresh_count--;
                v[i]->dirty = false;
            }
            return false;
        }
        struct buffer **head = cache_bucket(b->block);
        b->age = cache_age();
        b->older = l->fresh_count;
        b->queue = CLEAN;
        b->coded = false;
        b->dirty = true;
        cache_own(b);
        b->next = *head;
        __atomic_store_n(head, b, __ATOMIC_RELEASE);
        spin_unlock(lock);
        l->fresh[l->fresh_count++] = b;
    }
    return true;
}

void cache_dirty(struct buffer *b)
{
    if (b->dirty && !b->coded)
        return; // nobody cleans it during this share
    spin_lock(&cache_lock, RANK_CACHE);
    buffer_mark(b);
    spin_unlock(&cache_lock);
}

bool cache_mine(size_t start, size_t count)
{
    struct lot *l = lot_look();
    for (size_t i = start; i < start + count; i++) {
        struct buffer *b = buffer_find(i);
        if (b && !mine(l, b) && fresh(b))
            return false;
    }
    return true;
}

// Keep the slot and its warm frame for the next file.
static void recycle(struct lot *l, struct buffer *b)
{
    struct buffer *last = l->fresh[--l->fresh_count];
    l->fresh[b->older] = last;
    last->older = b->older;
    cache_unlink(b);
    page_cached(physical(b->page), false);
    cache_unjoined(b->slot);
    b->dirty = false;
    cache_unstock(&b, 1);
}

void cache_dead(size_t start, size_t count)
{
    struct lot *l = lot_own();
    for (size_t i = start; i < start + count; i++) {
        struct buffer *b = buffer_find(i);
        if (!b)
            continue;
        if (mine(l, b) && page_refs(physical(b->page)) == 1) {
            recycle(l, b);
            continue;
        }
        spin_lock(&cache_lock, RANK_CACHE);
        if (!fresh(b) && dead(b))
            cache_remove(b);
        spin_unlock(&cache_lock);
    }
}
