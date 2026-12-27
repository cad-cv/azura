// Block cache for vda. The kernel lock serializes metadata changes. Slots come
// in chunks and never move. kernel/writeback.c marks blocks dirty and decides
// what is written and when.
#include "journal.h"
#include "slotmap.h"
#include "stash.h"
#include <kernel/boot.h>
#include <kernel/timer.h>
#include <kernel/fast.h>
#include <kernel/share.h>
#include <kernel/smp.h>
#include <kernel/spin.h>

#define LATELY 64 // blocks of the caller that nobody may evict, see drop_cold
struct shelf *cache_shelf;
struct summary cache_sets[SETS];
unsigned cache_most;
static unsigned *owner; // slot of the block in a frame
static unsigned chunks, top, resident, hand; // top: slots that were ever used
static unsigned loosened; // members of LOOSE, among them some with a second owner

// Per CPU: frames of LOOSE that got a second owner less those that lost it. A
// frame may count on one CPU and be taken off on another, only the sum matters.
static struct {
    long count;
} __attribute__((aligned(64))) pinned[MAX_CPUS];

static size_t keep; // free pages a large cache leaves alone
static struct buffer *unused; // evicted slots below top
static bool growing;
struct cache_state cache = {.epoch = 1};

static struct batch {
    struct buffer *v[DISK_SEGMENTS];
    size_t epoch[DISK_SEGMENTS]; // of what is being written
    unsigned count;
    enum operation op;
    bool apart; // not a write of the volume's own
    void (*done)(void *, bool); // for transfers that bypass the cache
    void *arg;
} batches[DISK_MOST];
static struct wait_queue waiters;
static size_t clock = 1UL << 40, completions; // far enough from zero to go back
static unsigned narrow;
static unsigned moving; // blocks in flight, either way

// Tables for the most the cache can take. Only the sets have to be cleared.
void cache_setup(void)
{
    size_t pages = (RAM_END - RAM_BASE) / PAGE_SIZE, most = CACHE_SLOTS;
#ifndef CONFIG_KTEST
    if (ram_size / PAGE_SIZE / 4 * 3 > most)
        most = ram_size / PAGE_SIZE / 4 * 3;
    if (most > 1U << 31)
        most = 1U << 31;
#endif
    cache_most = most / CHUNK * CHUNK;
    keep = ram_size / PAGE_SIZE / 16;
    if (keep > 1UL << 18)
        keep = 1UL << 18;
    size_t shelves = cache_most / CHUNK, set = SUMMARY_WORDS(shelves) * 8;
    uintptr_t a = alloc_pages((pages * sizeof *owner + PAGE_SIZE - 1) / PAGE_SIZE),
              b = alloc_pages((shelves * sizeof *cache_shelf + SETS * set + PAGE_SIZE - 1) / PAGE_SIZE);
    if (!a || !b)
        panic("no memory for the tables of the block cache");
    owner = direct(a);
    char *sets = direct(b);
    cache_shelf = (struct shelf *)(sets + SETS * set);
    memset(sets, 0, SETS * set);
    for (unsigned i = 0; i < SETS; i++)
        summary_init(&cache_sets[i], (uint64_t *)(sets + i * set), shelves);
}

size_t cache_limit(void)
{
    return cache_most;
}

// Linear hashing: the table grows with every chunk, by splitting as many
// buckets in two. Blocks in a row share cache lines, others get mixed.
struct buffer **cache_bucket(size_t block)
{
    unsigned buckets = chunks * CHUNK, low = 1U << (31 - __builtin_clz(buckets)),
             i = (block + (block >> 15) * 0x9e3779b1UL) & (2UL * low - 1);
    if (i >= buckets)
        i -= low;
    return &cache_shelf[i / CHUNK].chunk->heads[i % CHUNK];
}

static bool grow(void)
{
    static size_t later;
    if (top < chunks * CHUNK)
        return true;
    if (top == cache_most || clock < later)
        return false;
    growing = true; // do not evict the cache for the sake of larger tables
    uintptr_t pa = alloc_pages(CHUNK_PAGES);
    growing = false;
    if (!pa) {
        later = clock + CHUNK;
        return false;
    }
    struct chunk *c = direct(pa);
    memset(c->heads, 0, sizeof c->heads);
    cache_shelf[chunks] = (struct shelf){.chunk = c};
    unsigned first = chunks++ * CHUNK, low = first ? 1U << (31 - __builtin_clz(first)) : 0;
    for (unsigned i = first; first && i < first + CHUNK; i++) {
        struct buffer **from = &cache_shelf[(i - low) / CHUNK].chunk->heads[i % CHUNK], **to = &c->heads[i % CHUNK];
        while (*from) {
            struct buffer *b = *from;
            if (cache_bucket(b->block) != &c->heads[i % CHUNK]) {
                from = &b->next;
                continue;
            }
            *from = b->next;
            b->next = NULL;
            *to = b;
            to = &b->next;
        }
    }
    return true;
}

// An empty cache needs no slots.
static void shrink(void)
{
    if (resident)
        return;
#ifdef CONFIG_KTEST
    long sum = loosened;
    for (unsigned i = 0; i < cpu_count; i++)
        sum -= pinned[i].count;
    if (sum)
        panic("pins of cached frames do not add up");
#endif
    while (chunks)
        free_pages(physical(cache_shelf[--chunks].chunk), CHUNK_PAGES);
    top = hand = 0;
    unused = NULL;
}

void cache_track(struct buffer *b)
{
    slot_put(ACTIVE, b->slot, b->dirty || b->mapped || b->io == WRITING || b->tid);
    slot_put(MAPPED, b->slot, b->mapped);
}

static void pin_count(int change)
{
    long *count = &pinned[this_cpu()->id].count; // only the sum means something, one may rise forever
    __atomic_store_n(count, *count + change, __ATOMIC_RELAXED);
}

// Resident frames that nobody else references.
static size_t loose_frames(void)
{
    long sum = loosened;
    for (unsigned i = 0; i < cpu_count; i++)
        sum -= __atomic_load_n(&pinned[i].count, __ATOMIC_RELAXED);
    return sum > 0 ? sum : 0;
}

void cache_loosen(unsigned slot, bool on)
{
    if (!on && slot_has(LOOSE, slot) && page_refs(physical(cache_slot(slot)->page)) > 1)
        pin_count(-1);
    loosened += on - slot_has(LOOSE, slot);
    slot_put(LOOSE, slot, on);
}

// The frame got its second owner or lost it. The same few libraries go back and
// forth all the time, so this leaves them in LOOSE and counts, which needs no
// lock. For each frame, its bit in LOOSE less what was counted is one if it has
// a single owner, else zero, in whatever order sharers come here: they only set
// bits, and drop_cold, which has the kernel to itself, takes them away.
// A new block in the lot of a CPU has one less, cache_joined makes up for that.
struct spin cache_lock __attribute__((aligned(64))); // also to set a bit

void cache_joined(unsigned slot)
{
    if (slot_has(LOOSE, slot))
        pin_count(-1); // another sharer was here first
    else
        cache_loosen(slot, true);
}

// A block leaves its lot and the cache before it was counted. If somebody mapped
// it and let go again the bit is set, and the counts say so twice.
void cache_unjoined(unsigned slot)
{
    if (!slot_has(LOOSE, slot))
        return;
    spin_lock(&cache_lock, RANK_CACHE);
    loosened--;
    slot_put(LOOSE, slot, false);
    pin_count(-1);
    spin_unlock(&cache_lock);
}

static bool idle_due; // a sharer dropped the last mapping of a frame in MAPPED

static void idle_all(void *arg)
{
    (void)arg;
    idle_due = false;
    for (unsigned i = 0; (i = slot_next(MAPPED, i, false)) != NO_SLOT; i++)
        buffer_idle(cache_slot(i));
}

bool cache_mapped(uintptr_t pa)
{
    return slot_has(MAPPED, owner[(pa - RAM_BASE) / PAGE_SIZE]);
}

void cache_pinned(uintptr_t pa, bool on)
{
    unsigned slot = owner[(pa - RAM_BASE) / PAGE_SIZE];
    if (on || slot_has(LOOSE, slot))
        pin_count(on ? 1 : -1);
    else {
        spin_lock(&cache_lock, RANK_CACHE);
        cache_joined(slot);
        spin_unlock(&cache_lock);
    }
    // The last store through a mapping may have followed an earlier sync.
    if (on || !slot_has(MAPPED, slot))
        return;
    if (cpu_exclusive())
        buffer_idle(cache_slot(slot));
    else if (!__atomic_exchange_n(&idle_due, true, __ATOMIC_RELAXED))
        share_later(idle_all, NULL); // only the holder of the kernel lock marks buffers
}

void cache_complete(unsigned slot, bool success)
{
    // The slot is free already. If the journal has to give up here, it writes
    // its superblock and may get this very one.
    struct batch copy = batches[slot], *q = &copy;
    batches[slot].count = 0;
    completions++;
    if (q->op == FLUSH_DISK) {
        cache.flushing = false;
        cache.flushes++;
        if (!success)
            cache.flush_failed = cache.flushes;
    }
    cache.writing -= q->op == WRITE_BLOCK && !q->apart;
    moving -= q->count;
    if (q->done)
        q->done(q->arg, success);
    for (unsigned i = 0; i < q->count; i++) {
        struct buffer *b = q->v[i];
        b->io = 0;
        if (success) {
            if (b->ckpt)
                journal_settle(b, true);
            if (b->queue == HOME && !b->ckpt)
                buffer_requeue(b);
        } else if (q->op == WRITE_BLOCK) {
            cache.dirty += !b->dirty;
            b->dirty = b->failed = true;
            b->epoch = q->epoch[i]; // still owed to the older one
            cache.failures++;
            if (b->ckpt)
                journal_settle(b, false);
            buffer_requeue(b);
        } else if (q->count > 1) {
            cache_remove(b);
            continue;
        } else
            b->failed = true;
        cache_track(b);
        if (b->mapped)
            buffer_idle(b); // perhaps the mapping went away in the meantime
    }
    // Retry one block at a time so a bad neighbor cannot fail this read.
    if (!success && q->op == READ_BLOCK && q->count > 1)
        narrow = 64;
    wake_all(&waiters);
    journal_step();
}

void cache_wake(void)
{
    completions++;
    wake_all(&waiters);
}

// Sleep until at least one request in flight completes.
int cache_wait(struct task *t)
{
    disk_kick();
    if (t) {
        sleep_on(t, &waiters, 0);
        return -EAGAIN;
    }
    if (disk_poller && disk_poller == this_cpu()->current && disk_spin())
        return 0;
    if (!power_finalizing && disk_park(&waiters))
        return 0;
    // No task switching during early root mount or final poweroff.
    size_t seen = completions;
    while (completions == seen) {
        if (power_finalizing)
            power_timeout();
        tick_resume(); // timer_irq stops the tick of a CPU without a task
        irq_wait();
        // SPIs target CPU 0, which may be spinning for the lock we hold.
        disk_poll();
        irq_dispatch(NULL);
    }
    return 0;
}

void cache_submit(enum operation op, struct buffer **v, unsigned count)
{
    void *pages[DISK_SEGMENTS];
    size_t epochs[DISK_SEGMENTS];
    for (unsigned i = 0; i < count; i++) {
        pages[i] = v[i]->page;
        epochs[i] = v[i]->epoch;
        v[i]->io = op == READ_BLOCK ? READING : WRITING;
        if (op == WRITE_BLOCK)
            buffer_clean(v[i]);
    }
    struct batch *q = &batches[disk_submit(op, count ? v[0]->block : 0, pages, count)];
    q->op = op;
    q->count = count;
    q->done = NULL;
    q->apart = false;
    for (unsigned i = 0; i < count; i++) {
        q->v[i] = v[i];
        q->epoch[i] = epochs[i];
    }
    cache.writing += op == WRITE_BLOCK;
    moving += count;
}

// The pages must stay unchanged until done runs, possibly from an interrupt.
void cache_write_raw(size_t block, void *const *pages, unsigned count, void (*done)(void *, bool), void *arg)
{
    struct batch *q = &batches[disk_submit(WRITE_BLOCK, block, pages, count)];
    *q = (struct batch){.op = WRITE_BLOCK, .done = done, .arg = arg};
    cache.writing++;
}

void cache_bypass(enum operation op, size_t block, void *const *pages, unsigned count, void (*done)(void *, bool),
                  void *arg)
{
    struct batch *q = &batches[disk_submit(op, block, pages, count)];
    *q = (struct batch){.op = op, .apart = true, .done = done, .arg = arg};
}

// Blocks on their way to the disk that count for behind or cache_push.
bool cache_flying(size_t since, bool home)
{
    for (unsigned i = 0; i < DISK_MOST; i++)
        for (unsigned j = 0; batches[i].op == WRITE_BLOCK && !batches[i].done && j < batches[i].count; j++) {
            struct buffer *b = batches[i].v[j];
            if (home ? b->ckpt && !b->tid : !b->ckpt && batches[i].epoch[j] <= since)
                return true;
        }
    return false;
}

bool buffer_idle(struct buffer *b)
{
    if (b->io || !b->page || page_refs(physical(b->page)) != 1)
        return false;
    // The last store may have followed an earlier sync. Account for it
    // before treating the now unpinned frame as an eviction candidate.
    if (b->mapped) {
        b->mapped = false;
        buffer_mark(b);
    }
    return true;
}

// Sharers may look next to one that adds or removes a block. A slot that was
// taken out can lead them into another chain, so they may miss a block that is
// there. That is fine for cache_peek and buffer_open, whose callers go the ordinary
// path then. Metadata of a change under way needs buffer_sure. They cannot find a wrong one,
// a slot that goes away or gets a new block says so before anything else.
struct buffer *buffer_find(size_t block)
{
    for (struct buffer *b = chunks ? __atomic_load_n(cache_bucket(block), __ATOMIC_ACQUIRE) : NULL; b;
         b = __atomic_load_n(&b->next, __ATOMIC_ACQUIRE))
        if (__atomic_load_n(&b->block, __ATOMIC_RELAXED) == block)
            return b;
    return NULL;
}

// A resident block for a sharer of the kernel lock, NULL if it needs a wait.
// Hits advance no clock. The age stays outside of LATELY, which would protect
// all of them. Skipping the store for recent blocks spares the other CPUs a
// cache miss.
static void visited(struct buffer *b)
{
    size_t now = clock - LATELY - 1;
    if ((long)(now - b->age) > LATELY)
        __atomic_store_n(&b->age, now, __ATOMIC_RELAXED);
}

char *cache_peek(size_t block)
{
    struct buffer *b = buffer_find(block);
    if (!b || b->io == READING || b->failed)
        return NULL;
    visited(b);
    return b->page;
}

struct buffer *buffer_ready(size_t block)
{
    struct buffer *b = buffer_sure(block);
    if (!b || b->io || b->failed)
        return NULL;
    visited(b);
    return b;
}

struct buffer *buffer_open(size_t block)
{
    struct buffer *b = buffer_find(block);
    if (!b || b->io == READING || b->failed || b->tid || b->ckpt)
        return NULL;
    visited(b);
    return b;
}

// Never says that it holds a block without its contents, see buffer_find.
void cache_vacate(struct buffer *b)
{
    __atomic_store_n(&b->block, NOWHERE, __ATOMIC_RELAXED);
    __atomic_store_n(&b->next, unused, __ATOMIC_RELEASE);
    unsigned slot = b->slot;
    memset(&b->age, 0, sizeof *b - offsetof(struct buffer, age));
    b->slot = slot;
    unused = b;
    resident--;
}

void cache_remove(struct buffer *b)
{
    cache_unlink(b);
    page_cached(physical(b->page), false);
    cache_loosen(b->slot, false);
    free_pages(physical(b->page), 1);
    buffer_clean(b);
    b->mapped = b->io = 0;
    b->tid = 0;
    cache_track(b);
    cache_vacate(b);
}

// Unmounting after a journal abort: forget all changes. The log brings back
// the committed ones, and unwritable blocks would stay in memory for good.
void cache_disown(void)
{
    while (moving)
        cache_wait(NULL);
    for (unsigned i = 0; (i = slot_next(ACTIVE, i, false)) != NO_SLOT; i++) {
        struct buffer *b = cache_slot(i);
        b->ckpt = b->tid = b->logged = 0;
        if (!buffer_idle(b)) {
            if (b->queue == HOME)
                buffer_requeue(b);
            cache_track(b);
            continue;
        }
        cache.failures -= b->failed;
        b->failed = false;
        cache_remove(b);
    }
}

static bool evictable(struct buffer *b)
{
    return buffer_idle(b) && !b->dirty && !b->tid;
}

// Free the frames of up to count cold blocks. Looks at a few candidates only,
// from where the last call stopped. Those in recent use get a second chance
// and count as old the next time. If all of them are, the oldest one goes.
// Callers may still use blocks they just looked up, so those of the last
// LATELY lookups stay, unless nothing else is left and need says that there
// must be one. Else a fault and its readahead could evict each other's blocks
// forever if mappings hold all others. Other tasks reclaim while
// disk_owner is parked, so a block in use across a wait must be held.
static unsigned drop(unsigned count, bool need)
{
    struct buffer *oldest = NULL;
    size_t best = 0, old = loose_frames() / 2 + LATELY;
    unsigned freed = 0, seen = 0, start = hand;
    for (bool wrapped = false; freed < count && seen < 128;) {
        unsigned slot = slot_next(LOOSE, hand, true);
        if (slot == NO_SLOT || (wrapped && slot >= start)) {
            if (wrapped)
                break;
            wrapped = true;
            hand = 0;
            continue;
        }
        hand = slot + 1;
        struct buffer *b = cache_slot(slot);
        if (!evictable(b)) { // still being read, or it has another owner
            if (!b->io && page_refs(physical(b->page)) > 1)
                cache_loosen(slot, false);
            continue;
        }
        size_t age = clock - b->age;
        if (age > old) {
            cache_remove(b);
            freed++;
            continue;
        }
        if (!oldest || age > best) {
            oldest = b;
            best = age;
        }
        if (age > LATELY) {
            b->age -= old;
            seen++;
        }
    }
    if (!freed && oldest && (need || best > LATELY)) {
        cache_remove(oldest);
        freed = 1;
    }
    return freed;
}

// A frame may have lost its bit in LOOSE while it was mapped, and spare
// references hide that it is not any more.
static unsigned drop_cold(unsigned count, bool need)
{
    unsigned freed = drop(count, need);
    return freed || !stash_empty() ? freed : drop(count, need);
}

// For the page allocator. Nothing here waits.
bool cache_reclaim(void)
{
    return disk_blocks && !growing && drop_cold(64, true);
}

size_t cache_resident(void)
{
    return resident;
}

// Without a disk nobody can save the dirty blocks any more.
void cache_drop(void)
{
    if (disk_owner)
        return;
    for (unsigned i = 0; i < top; i++) {
        struct buffer *b = cache_slot(i);
        if (!disk_blocks && buffer_idle(b) && b->dirty && !b->ckpt) {
            cache.failures -= b->failed;
            b->failed = false;
            buffer_clean(b);
        }
        if (evictable(b))
            cache_remove(b);
    }
    shrink();
}

// Make a slot free. Rather write dirty blocks, and wait for that, than live on
// the few clean ones that were read just now.
static int free_slot(bool optional)
{
    if (drop_cold(16, false))
        return 0;
    writeback(optional ? disk_slots / 2 : 1);
    if (optional || cache.writing)
        return -EAGAIN;
    if (drop_cold(1, true))
        return 0;
    if (cache.failures && cache.failures == cache.dirty && cache_retry())
        return -EIO;
    return disk_stats.inflight ? -EAGAIN : -ENOMEM;
}

void cache_own(struct buffer *b)
{
    uintptr_t pa = physical(b->page);
    owner[(pa - RAM_BASE) / PAGE_SIZE] = b->slot;
    page_cached(pa, true);
}

// An empty slot for a sharer that holds cache_lock. When the cache would have
// to grow or to evict something, the ordinary path does that.
struct buffer *cache_empty_slot(void)
{
    struct buffer *b = unused;
    if (b)
        unused = b->next;
    else if (top < chunks * CHUNK) {
        b = cache_slot(top);
        *b = (struct buffer){.block = NOWHERE, .slot = top++};
    } else
        return NULL;
    resident++;
    return b;
}

bool cache_tight(void)
{
    return resident > CACHE_SLOTS && !pages_plenty(keep);
}

// An age outside of LATELY, see drop_cold.
size_t cache_age(void)
{
    return clock - LATELY - 1;
}

// Bind a frame to an absent block. -EAGAIN asks the caller to wait and retry.
static int claim(size_t block, struct buffer **out, bool optional)
{
    // A large cache replaces its own blocks before memory runs out.
    if (resident >= CACHE_SLOTS && !pages_plenty(keep))
        drop_cold(16, false);
    int err = unused || grow() ? 0 : free_slot(optional);
    if (err)
        return err;
    uintptr_t pa = alloc_pages(1);
    if (!pa) {
        // Only clean frames can be reclaimed on the spot. Wait for dirty ones.
        if (!optional)
            writeback(1);
        return disk_stats.inflight ? -EAGAIN : -ENOMEM;
    }
    // The allocator may have evicted blocks, but it never takes slots.
    struct buffer *b = unused, **head = cache_bucket(block);
    unsigned slot = b ? b->slot : top++;
    if (b)
        unused = b->next;
    else
        b = cache_slot(slot);
    resident++;
    *b = (struct buffer){.page = direct(pa), .block = block, .age = ++clock, .slot = slot, .next = *head};
    *head = b;
    cache_own(b);
    cache_loosen(slot, true);
    *out = b;
    return 0;
}

static void read_run(struct buffer *b, unsigned ahead)
{
    struct buffer *v[DISK_SEGMENTS] = {b};
    unsigned count = 1;
    if (narrow) {
        narrow--;
        ahead = 0;
    }
    b->io = READING;
    while (count <= ahead && count < DISK_SEGMENTS && b->block + count < disk_blocks &&
           !buffer_find(b->block + count) && !claim(b->block + count, &v[count], true))
        v[count++]->io = READING;
    cache_submit(READ_BLOCK, v, count);
}

// Start a read nobody waits for yet.
int cache_prefetch(size_t block, unsigned count)
{
    struct buffer *b;
    if (disk_full() || block >= disk_blocks || claim(block, &b, true))
        return -EAGAIN;
    read_run(b, count - 1);
    disk_kick();
    return 0;
}

int buffer_get(struct task *t, size_t block, struct buffer **out, bool blank, unsigned ahead)
{
    if (block >= disk_blocks)
        return -EIO;
    for (;;) {
        struct buffer *b = buffer_find(block);
        if (b && b->io != READING) {
            if (b->failed) {
                b->failed = false;
                if (b->dirty) {
                    cache.failures--;
                    buffer_requeue(b);
                } else
                    cache_remove(b);
                return -EIO;
            }
            b->age = ++clock;
            *out = b;
            return 0;
        }
        if (!b && (blank || !disk_full())) {
            int err = claim(block, &b, false);
            if (!err && blank) {
                *out = b;
                return 0;
            }
            if (!err)
                read_run(b, ahead);
            else if (err != -EAGAIN)
                return err;
        }
        int err = cache_wait(t);
        if (err)
            return err;
    }
}

// Every mapped page asks this, so never scan the slots here. With a nearly
// full cache that held the kernel lock for minutes. A block that is both
// pinned and in flight counts twice, but only until its request completes.
// Mapped files may not take the memory that a large cache leaves alone, and
// have to leave it enough slots for some readahead.
bool cache_room(unsigned count)
{
    size_t slack = (cache_most - CACHE_SLOTS) / 128, need = moving + (size_t)count + (slack < 4096 ? slack : 4096);
    size_t last = resident >= CACHE_SLOTS ? keep : 512; // frame_alloc stops at 256
    size_t room = cache_most - resident;
    if (room >= need && pages_plenty(last + need))
        return true; // mostly without a look at the counts of all CPUs
    size_t spare = free_page_count();
    spare = spare > last ? spare - last : 0;
    room = room < spare ? room : spare;
    // Spare references pin frames too, only the holder of the lock gets them back.
    return loose_frames() + room >= need || (cpu_exclusive() && stash_empty() && loose_frames() + room >= need);
}

// Memory is short and only clean frames can be freed on the spot. Start
// writing and queue t until something completes. False if nothing is owed.
bool cache_clean(struct task *t)
{
    if (cache.dirty && !cache.failures)
        writeback(0);
    if (!disk_stats.inflight)
        return false;
    cache_wait(t);
    return true;
}

struct buffer *frame_owner(char *page)
{
    uintptr_t pa = physical(page);
    unsigned slot = top && pa >= RAM_BASE && pa < RAM_END ? owner[(pa - RAM_BASE) / PAGE_SIZE] : NO_SLOT;
    struct buffer *b = slot < top ? cache_slot(slot) : NULL; // the entry may be from long ago
    return b && b->page == page ? b : NULL;
}

void buffer_touch(struct buffer *b)
{
    b->age = ++clock;
}
