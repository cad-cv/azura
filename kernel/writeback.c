// Dirty blocks and when they reach the disk. buffer_mark puts them in queues by
// age, cache_sync serves sync and fsync, cache_throttle holds back writers and
// cache_tick runs the periodic flusher, which works from interrupts and never
// sleeps. None of them looks at blocks that need no write.
#include "journal.h"
#include "slotmap.h"
#include <kernel/swap.h>
#include <kernel/ksm.h>

#define DIRTY_LEAST 4096 // 16 MiB, or a 64th of the memory
#define DIRTY_MOST 65536 // whose loss or sync still is bearable
#define FLUSH_TICKS 500 // Data older than two rounds of 5 s goes out.
#define MAPPED_ROUNDS 6 // Shared mappings hide their stores, rewrite each 30 s.

static struct {
    unsigned oldest, newest;
} queues[QUEUES]; // slots plus one

static struct buffer *at(unsigned link)
{
    return link ? cache_slot(link - 1) : NULL;
}

// Dirty blocks by place, hashed by ranges of 16 MiB. Whoever frees a file does
// not have to look at all the others.
#define RANGE 4096u
static unsigned ranges[16384];

static unsigned *range(size_t block)
{
    return &ranges[(block / RANGE) % (sizeof ranges / sizeof *ranges)];
}

static void index_add(struct buffer *b)
{
    unsigned *head = range(b->block);
    b->before = 0;
    if ((b->after = *head))
        at(b->after)->before = b->slot + 1;
    *head = b->slot + 1;
}

static void dequeue(struct buffer *b)
{
    if (!b->queue)
        return;
    *(b->older ? &at(b->older)->newer : &queues[b->queue].oldest) = b->newer;
    *(b->newer ? &at(b->newer)->older : &queues[b->queue].newest) = b->older;
    *(b->before ? &at(b->before)->after : range(b->block)) = b->after;
    if (b->after)
        at(b->after)->before = b->before;
    b->queue = CLEAN;
}

void buffer_mark(struct buffer *b)
{
    b->coded = false;
    if (b->dirty) {
        cache_track(b);
        return;
    }
    b->dirty = true;
    cache_track(b);
    cache.dirty++;
    b->epoch = cache.epoch;
    // The journal marks what it committed, and sets ckpt right after that.
    b->queue = b->failed ? FAILED : b->logged ? HOME : DATA;
    b->logged = false;
    b->newer = 0;
    b->older = queues[b->queue].newest;
    *(b->older ? &at(b->older)->newer : &queues[b->queue].oldest) = b->slot + 1;
    queues[b->queue].newest = b->slot + 1;
    index_add(b);
}

void buffer_clean(struct buffer *b)
{
    cache.dirty -= b->dirty;
    b->dirty = false;
    dequeue(b);
    b->logged = b->tid;
    cache_track(b);
}

// Such blocks go to the front, dated so that the order stays right.
void buffer_requeue(struct buffer *b)
{
    dequeue(b);
    if (!b->dirty)
        return;
    b->queue = b->failed ? FAILED : b->ckpt ? HOME : DATA;
    struct buffer *next = at(queues[b->queue].oldest);
    if (next && next->epoch < b->epoch)
        b->epoch = next->epoch;
    b->older = 0;
    b->newer = queues[b->queue].oldest;
    *(next ? &next->older : &queues[b->queue].newest) = b->slot + 1;
    queues[b->queue].oldest = b->slot + 1;
    index_add(b);
}

bool cache_retry(void)
{
    struct buffer *b = at(queues[FAILED].oldest);
    if (!b)
        return false;
    b->failed = false;
    cache.failures--;
    buffer_requeue(b);
    return true;
}

static bool writable_now(struct buffer *b)
{
    // A held metadata block may be changing for a later transaction.
    return b && b->dirty && !b->io && !b->failed && !(b->ckpt && page_refs(physical(b->page)) > 1);
}

// Write the dirty neighborhood of b as one request.
void write_run(struct buffer *b)
{
    struct buffer *v[DISK_SEGMENTS], *p;
    unsigned count = 0;
    while (count++ < DISK_SEGMENTS / 2 && b->block && writable_now(p = buffer_find(b->block - 1)))
        b = p;
    for (count = 0; count < DISK_SEGMENTS && writable_now(b); b = buffer_find(b->block + 1))
        v[count++] = b;
    cache_submit(WRITE_BLOCK, v, count);
}

// Submit the blocks of a queue dated up to an epoch while enough request slots
// stay free. Few cannot be written: they are held, or in flight already.
enum { NOTHING, HELD, SENT }; // what was found

static int drain(enum queue q, size_t since, unsigned reserve)
{
    int found = NOTHING;
    for (struct buffer *b, *kept = NULL; (b = at(kept ? kept->newer : queues[q].oldest)) && b->epoch <= since;) {
        if (q == DATA && b->ckpt) {
            buffer_requeue(b);
            continue;
        }
        if (disk_stats.inflight + reserve >= disk_slots)
            return SENT;
        if (writable_now(b)) {
            write_run(b);
            found = SENT;
        } else {
            kept = b;
            found = found ? found : HELD;
        }
    }
    return found;
}

// False once nothing more could be submitted.
static bool write_since(size_t since, unsigned reserve)
{
    bool found = drain(DATA, since, reserve) == SENT;
    found |= drain(HOME, since, reserve) == SENT;
    disk_kick();
    return found;
}

void writeback(unsigned reserve)
{
    write_since(SIZE_MAX, reserve);
}

// Write a few blocks now and wait for them.
int cache_writeout(size_t block, unsigned count)
{
    for (unsigned waiting = 0; waiting < 2; waiting++)
        for (unsigned i = 0; i < count;) {
            struct buffer *b = buffer_find(block + i);
            if (b && b->failed)
                return -EIO;
            if (writable_now(b) && !disk_full())
                write_run(b);
            else if (b && (b->dirty || (waiting && b->io == WRITING)))
                cache_wait(NULL);
            else
                i++;
        }
    return 0;
}

// For a commit: write file data dated up to an epoch. For a checkpoint: write
// committed metadata home. True while such blocks remain.
bool cache_push(size_t since, bool home)
{
    bool left = drain(home ? HOME : DATA, home ? SIZE_MAX : since, 1);
    disk_kick();
    return left || cache_flying(since, home);
}

// Freed file blocks. Saving their contents would only cost time, unless the
// commit in progress still promises them to the file.
void buffer_discard(struct buffer *b)
{
    if (!b || !b->dirty || b->tid || b->ckpt || b->io || page_refs(physical(b->page)) != 1)
        return;
    if (journal.committing && b->epoch <= journal.committing->epoch)
        return;
    cache.failures -= b->failed;
    b->failed = b->mapped = false;
    buffer_clean(b);
}

void cache_discard(size_t start, size_t count)
{
    if (count < RANGE) {
        for (size_t i = start; i < start + count; i++)
            buffer_discard(buffer_find(i));
        return;
    }
    for (size_t i = start / RANGE; i <= (start + count - 1) / RANGE; i++)
        for (struct buffer *b = at(*range(i * RANGE)), *next; b; b = next) {
            next = at(b->after);
            if (b->block - start < count)
                buffer_discard(b);
        }
}

static unsigned dirt(void)
{
    unsigned limit = cache_most / 48;
    return limit < DIRTY_LEAST ? DIRTY_LEAST : limit > DIRTY_MOST ? DIRTY_MOST : limit;
}

bool cache_full_of_dirt(void)
{
    return cache.dirty > dirt() / 2;
}

// Writers pause here with too much unsaved. That bounds both the loss in a
// crash and the length of a sync, and keeps clean victims around.
void cache_throttle(void)
{
    unsigned limit = dirt();
    // Start early, so that copying and writing overlap.
    if (cache.dirty > limit / 2 && disk_stats.inflight < disk_slots / 2 && !cache.failures)
        writeback(disk_slots / 2);
    if (cache.dirty <= limit)
        return;
    while (cache.dirty > limit / 4 * 3 && !cache.failures) {
        writeback(1);
        if (!disk_stats.inflight)
            return;
        cache_wait(NULL);
    }
}

static bool behind(size_t since)
{
    struct buffer *b;
    while ((b = at(queues[DATA].oldest)) && b->ckpt)
        buffer_requeue(b);
    return (b && b->epoch <= since) || cache_flying(since, false);
}

// EL0 stores bypass the buffer dirty bit. Count writable aliases as dirty.
static void mark_mapped(void)
{
    for (unsigned i = 0; (i = slot_next(MAPPED, i, false)) != NO_SLOT; i++) {
        struct buffer *b = cache_slot(i);
        if (power_finalizing || page_refs(physical(b->page)) == 1)
            b->mapped = false;
        buffer_mark(b);
    }
}

// Report write errors once. The blocks stay dirty for another attempt.
static bool failed(void)
{
    if (!cache.failures)
        return false;
    while (cache_retry())
        ;
    cache.failures = 0;
    return true;
}

// progress holds CLEANING plus the epoch to clean, then the number of
// the flush that covers it. Later writers cannot extend the wait.
#define CLEANING (1UL << 63)

int cache_sync(struct task *t)
{
    if (!disk_blocks) // a USB disk may be gone together with its changes
        return disk_mounted() ? -EIO : 0;
    size_t local = 0, *progress = t ? &t->progress : &local;
    // Include writable aliases once per sync, even on the second msync of a
    // still-live mapping.
    if (!*progress)
        mark_mapped();
    if (journal.running && !(*progress & CLEANING)) {
        int done = journal_sync(t);
        if (done < 0)
            return done;
        if (done)
            return failed() ? -EIO : 0;
    }
    if (!*progress)
        *progress = CLEANING | cache.epoch++;
    for (;;) {
        if (!(*progress & CLEANING)) {
            if (cache.flushes >= *progress)
                return cache.flush_failed >= *progress ? -EIO : 0;
        } else {
            if (failed())
                return -EIO;
            // Others may dirty blocks without end. Leave a slot for the flush and
            // stop feeding the disk once the old ones are out.
            bool old = behind(*progress & ~CLEANING);
            if (old)
                writeback(1);
            if (!old && !cache.flushing && !disk_full()) {
                cache_submit(FLUSH_DISK, NULL, 0);
                cache.flushing = true;
                *progress = cache.flushes + 1;
            }
        }
        int err = cache_wait(t);
        if (err)
            return err;
    }
}

// Every round writes what an earlier round already found dirty. Half of the
// request slots stay free for readers and for a sync in progress.
bool cache_behind; // old data is left, so the next tick has work

void cache_tick(uint64_t ticks)
{
    if (!power_finalizing)
        swap_tick();
    if (!power_finalizing)
        ksm_tick(ticks);
    static size_t due, seen;
    static unsigned rounds;
    if (!disk_blocks || power_finalizing)
        return;
    if (!(ticks % FLUSH_TICKS)) {
        if (!(++rounds % MAPPED_ROUNDS))
            mark_mapped();
        due = seen;
        seen = cache.epoch++;
        cache_behind = true;
    }
    if (cache_behind)
        cache_behind = write_since(due, disk_slots / 2);
    if (!(ticks % 10))
        journal_expire(monotonic_ns());
}
