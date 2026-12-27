// Commit and checkpoint engine. journal_step moves one state machine along
// from interrupts and waiting tasks: copy and write the log, flush, write the
// commit block, flush, and later write blocks home to free log space.
#include "journal.h"
#include <kernel/boot.h>
#include <kernel/smp.h>

#define SEGMENTS 160 // LOG_LIST blocks and their revoke blocks, plus commit
#define RESERVE (DISK_SEGMENTS + 1)

static enum state {
    IDLE,
    LOGGING,
    LOG_FLUSH,
    COMMITTING,
    COMMIT_FLUSH,
    HOMING,
    HOME_FLUSH,
    SUPER_WRITE,
    SUPER_FLUSH
} state;

// Consecutive log blocks with stable copies, written in one or more pieces.
static struct segment {
    void *pages[DISK_SEGMENTS];
    unsigned pos, count, sent, pending;
} queue[SEGMENTS];

static unsigned built, submitted, retired; // free running queue positions
static unsigned flying; // log and superblock writes in flight
static size_t ticket; // flush to wait for
static byte *reserve[RESERVE], *super_copy;
static unsigned reserved;
static unsigned new_tail; // transaction that becomes the tail
static bool commit_first; // the running transaction pins the tail

// Where each logged transaction starts and how many of its blocks still
// have to be written home. The log may forget it once none are left.
static struct {
    unsigned start, owed;
} history[LOG_HISTORY];

static byte *take_page(void)
{
    uintptr_t pa = alloc_pages(1);
    if (pa)
        return direct(pa);
    return reserved ? reserve[--reserved] : NULL;
}

static void give_page(byte *page)
{
    if (reserved < RESERVE)
        reserve[reserved++] = page;
    else
        free_pages(physical(page), 1);
}

bool engine_open(void)
{
    while (reserved <= RESERVE) {
        uintptr_t pa = alloc_pages(1);
        if (!pa)
            return false;
        if (reserved == RESERVE) {
            super_copy = direct(pa);
            break;
        }
        reserve[reserved++] = direct(pa);
    }
    built = submitted = retired = flying = 0;
    commit_first = false;
    state = IDLE;
    memset(history, 0, sizeof history);
    return true;
}

bool engine_idle(void)
{
    return state == IDLE;
}

void engine_close(void)
{
    while (flying)
        cache_wait(NULL);
    for (; retired != built; retired++)
        for (unsigned i = 0; i < queue[retired % SEGMENTS].count; i++)
            if (queue[retired % SEGMENTS].pages[i])
                free_pages(physical(queue[retired % SEGMENTS].pages[i]), 1);
    while (reserved)
        free_pages(physical(reserve[--reserved]), 1);
    if (super_copy)
        free_pages(physical(super_copy), 1);
    super_copy = NULL;
    state = IDLE;
}

static unsigned space(void)
{
    unsigned size = journal.last - journal.first;
    return size - (journal.head + size - journal.tail) % size;
}

// Log blocks for this many changes: descriptors, revokes, commit and slack.
static unsigned cost(unsigned count, unsigned revokes)
{
    return count + count / (DISK_SEGMENTS - 1) + revokes / LOG_REVOKES + 5;
}

// May another operation join the running transaction? Space for it is set
// aside now, because a full log could otherwise block its own commit.
bool journal_room(void)
{
    struct transaction *t = journal.running;
    if (journal.committing && journal.copied < journal.committing->count)
        return false;
    unsigned held = journal.committing ? cost(journal.committing->count, journal.committing->revokes) : 0;
    if (t->count + journal.credits > LOG_LIST ||
        cost(t->count + journal.credits, t->revokes + journal.credits) + held >= space()) {
        if (t->count || t->revokes)
            journal.wanted = t->tid;
        if (!journal.committing)
            journal.crowded = true;
        return false;
    }
    return true;
}

// The same for sharers of the kernel lock, all of whom may use up their credits
// at once. When it is time to commit, the ordinary path takes over.
bool journal_shared(void)
{
    struct transaction *t = journal.running;
    if (!journal.active || journal.handles || (int)(journal.wanted - t->tid) >= 0 ||
        (journal.committing && journal.copied < journal.committing->count))
        return false;
    unsigned count = __atomic_load_n(&t->count, __ATOMIC_RELAXED), most = count + cpu_count * SHARER_CREDITS;
    unsigned held = journal.committing ? cost(journal.committing->count, journal.committing->revokes) : 0;
    return count < journal.limit && most <= LOG_LIST && cost(most, t->revokes) + held < space() &&
           __atomic_load_n(&t->freed.count, __ATOMIC_RELAXED) <= ext_spare.blocks / 2;
}

void journal_owe(struct buffer *b, unsigned tid)
{
    if (b->ckpt)
        history[b->ckpt % LOG_HISTORY].owed--;
    b->ckpt = tid;
    if (tid)
        history[tid % LOG_HISTORY].owed++;
}

void journal_settle(struct buffer *b, bool success)
{
    if (success && journal.active)
        journal_owe(b, 0);
    else if (journal.active)
        journal_abort("cannot write metadata home");
}

static void raw_done(void *arg, bool success)
{
    struct segment *s = arg;
    flying--;
    if (s)
        s->pending--;
    if (!success)
        journal_abort("log write failed");
}

static void raw_write(size_t block, void **pages, unsigned count, struct segment *s)
{
    // The raw device may have cached the old contents.
    for (unsigned i = 0; i < count; i++) {
        struct buffer *b = buffer_find(block + i);
        if (b && !b->io)
            memcpy(b->page, pages[i], PAGE_SIZE);
    }
    flying++;
    cache_write_raw(block, pages, count, raw_done, s);
}

// Keep what is on disk as it is, but leave a note in the log's superblock.
// The next mount replays the log and e2fsck checks everything.
void journal_abort(const char *why)
{
    if (!journal.active)
        return;
    klog(KERN_ERR, "[ext4] journal aborted, now read-only: %s", why);
    journal.active = false;
    journal.aborted = true;
    ext_writable = false;
    cache_wake(); // whoever waits for a commit gives up
    if (state == SUPER_WRITE || disk_full())
        return;
    putbig(journal.super + 32, -EIO);
    journal_superblock(big(journal.super + 28), big(journal.super + 24));
    void *page = super_copy;
    memcpy(page, journal.super, PAGE_SIZE);
    raw_write(journal_block(0, NULL), &page, 1, NULL);
}

static unsigned advance(unsigned pos, unsigned count)
{
    unsigned size = journal.last - journal.first;
    return journal.first + (pos - journal.first + count) % size;
}

static struct segment *enqueue(unsigned count)
{
    struct segment *s = &queue[built++ % SEGMENTS];
    s->pos = journal.head;
    s->count = count;
    s->sent = s->pending = 0;
    journal.head = advance(journal.head, count);
    return s;
}

static void block_header(byte *p, unsigned type, unsigned tid)
{
    putbig(p, JOURNAL_MAGIC);
    putbig(p + 4, type);
    putbig(p + 8, tid);
}

// Describe and copy up to 29 blocks, one disk request with the descriptor.
static bool copy_blocks(struct transaction *t)
{
    void *pages[DISK_SEGMENTS];
    unsigned want = t->count - journal.copied + 1, got = 0;
    if (want > DISK_SEGMENTS)
        want = DISK_SEGMENTS;
    if (built - retired == SEGMENTS)
        return false;
    while (got < want && (pages[got] = take_page()))
        got++;
    if (got < 2) {
        if (got)
            give_page(pages[0]);
        return false;
    }
    byte *desc = pages[0], *tag = desc + 12;
    memset(desc, 0, PAGE_SIZE);
    block_header(desc, DESCRIPTOR, t->tid);
    unsigned seq = __builtin_bswap32(t->tid);
    for (unsigned i = 1; i < got; i++) {
        struct buffer *b = t->list[journal.copied++];
        byte *copy = pages[i];
        memcpy(copy, b->page, PAGE_SIZE);
        unsigned flags = (i > 1 ? TAG_SAME_UUID : 0) | (i == got - 1 ? TAG_LAST : 0);
        if (big(copy) == JOURNAL_MAGIC) {
            put32(copy, 0);
            flags |= TAG_ESCAPE;
        }
        uint32_t sum = 0;
        if (journal.incompat & (HAS_CSUM2 | HAS_CSUM3))
            sum = crc32c(crc32c(journal.seed, &seq, 4), copy, PAGE_SIZE);
        putbig(tag, b->block);
        if (journal.incompat & HAS_64BIT)
            putbig(tag + 8, b->block >> 32);
        if (journal.incompat & HAS_CSUM3) {
            putbig(tag + 4, flags);
            putbig(tag + 12, sum);
        } else {
            sum &= 0xffff;
            putbig(tag + 4, (journal.incompat & HAS_CSUM2 ? sum << 16 : 0) | flags);
        }
        tag += tag_size();
        if (i == 1) {
            memcpy(tag, journal.super + 48, 16);
            tag += 16;
        }
    }
    journal_seal(desc);
    struct segment *s = enqueue(got);
    memcpy(s->pages, pages, got * sizeof *pages);
    return true;
}

static void begin(void)
{
    struct transaction *t = journal.running, *next = journal.spare;
    // Sharers log the superblock, but count only in memory.
    struct buffer *super = buffer_find(0);
    if (super && super->tid == t->tid)
        ext_counts((byte *)super->page);
    journal.committing = t;
    journal.running = next;
    journal.spare = NULL;
    next->tid = t->tid + 1;
    next->count = next->revokes = 0;
    journal.copied = 0;
    history[t->tid % LOG_HISTORY].start = journal.head;
    history[t->tid % LOG_HISTORY].owed = 0;
    t->epoch = cache.epoch++;
    // Revoke blocks are private already and go out as they are.
    for (unsigned left = t->revokes; t->revoked;) {
        byte *page = t->revoked;
        t->revoked = *revoke_next(page);
        *revoke_next(page) = NULL;
        unsigned used = (left - 1) % LOG_REVOKES + 1;
        left -= used;
        block_header(page, REVOKE, t->tid);
        putbig(page + 12, 16 + used * revoke_size());
        journal_seal(page);
        enqueue(1)->pages[0] = page;
    }
    state = LOGGING;
}

static void retire(void)
{
    while (retired != submitted) {
        struct segment *s = &queue[retired % SEGMENTS];
        if (s->pending)
            return;
        for (unsigned i = 0; i < s->count; i++)
            give_page(s->pages[i]);
        retired++;
    }
}

static void submit(void)
{
    while (submitted != built && !disk_full()) {
        struct segment *s = &queue[submitted % SEGMENTS];
        unsigned run, count = s->count - s->sent;
        size_t block = journal_block(advance(s->pos, s->sent), &run);
        if (count > run)
            count = run;
        s->pending++;
        s->sent += count;
        raw_write(block, s->pages + s->sent - count, count, s);
        if (s->sent == s->count)
            submitted++;
    }
}

// The transaction is durable. Its blocks may go home, freed ones may be used.
static void finish(struct transaction *t)
{
    for (unsigned i = 0; i < t->count; i++) {
        struct buffer *b = t->list[i];
        bool gone = freed_has(&t->freed, b->block);
        if (b->tid == t->tid) {
            b->tid = 0;
            if (gone)
                buffer_clean(b);
            else
                buffer_mark(b);
        }
        journal_owe(b, gone ? 0 : t->tid);
    }
    freed_clear(&t->freed);
    journal.committed = t->tid;
    journal.committing = NULL;
    journal.spare = t;
}

static bool commit_block(struct transaction *t)
{
    if (built - retired == SEGMENTS)
        return false;
    byte *page = take_page();
    if (!page)
        return false;
    uint64_t now = realtime_offset() + monotonic_ns();
    memset(page, 0, PAGE_SIZE);
    block_header(page, COMMIT, t->tid);
    putbig(page + 48, now / 1000000000 >> 32);
    putbig(page + 52, now / 1000000000);
    putbig(page + 56, now % 1000000000);
    if (journal.incompat & (HAS_CSUM2 | HAS_CSUM3))
        putbig(page + 16, crc32c(journal.seed, page, PAGE_SIZE));
    enqueue(1)->pages[0] = page;
    return true;
}

// Ask for a flush that covers everything completed so far.
static bool flush(void)
{
    if (cache.flushing || disk_full())
        return false;
    cache_submit(FLUSH_DISK, NULL, 0);
    cache.flushing = true;
    ticket = cache.flushes + 1;
    return true;
}

static bool flushed(void)
{
    if (cache.flushes < ticket)
        return false;
    if (cache.flush_failed >= ticket)
        journal_abort("cache flush failed");
    return journal.active;
}

static bool homed(void)
{
    unsigned oldest = journal.tail_tid;
    while (oldest != journal.running->tid && !history[oldest % LOG_HISTORY].owed)
        oldest++;
    unsigned half = journal.tail_tid + (journal.running->tid - journal.tail_tid + 1) / 2;
    if (oldest != journal.running->tid && (journal.closing || (int)(oldest - half) < 0))
        return false;
    new_tail = oldest;
    return true;
}

static void write_super(void)
{
    void *page = super_copy;
    bool none = new_tail == journal.running->tid;
    journal_superblock(none ? journal.head : history[new_tail % LOG_HISTORY].start, new_tail);
    memcpy(page, journal.super, PAGE_SIZE);
    raw_write(journal_block(0, NULL), &page, 1, NULL);
}

// One transition. False when the machine has to wait for I/O or for work.
static bool advance_state(void)
{
    struct transaction *t = journal.committing;
    switch (state) {
    case IDLE: {
        t = journal.running;
        bool vacant = journal.tail == journal.head;
        bool full = journal.crowded || journal.closing || t->tid - journal.tail_tid > LOG_HISTORY / 2;
        if ((t->count || t->revokes) && !journal.handles && (int)(journal.wanted - t->tid) >= 0 &&
            (vacant || !full || commit_first)) {
            if (cost(t->count, t->revokes) >= space()) {
                // Larger than an operation should be. Empty the log for it if possible.
                if (vacant || commit_first) {
                    journal_abort("transaction exceeds the log");
                    return false;
                }
                journal.crowded = true;
                return true;
            }
            commit_first = false;
            begin();
            return true;
        }
        if (vacant)
            journal.crowded = false;
        if (vacant || !full)
            return false;
        state = HOMING;
        return true;
    }
    case LOGGING:
        while (journal.copied < t->count && copy_blocks(t))
            ;
        submit();
        retire();
        if (cache_push(t->epoch, false) || journal.copied < t->count || retired != built || !commit_block(t))
            return false;
        // The commit block waits in the queue until the rest is on the medium.
        state = LOG_FLUSH;
        ticket = 0;
        return true;
    case LOG_FLUSH:
        if (!ticket && !flush())
            return false;
        if (!flushed())
            return false;
        state = COMMITTING;
        return true;
    case COMMITTING:
        submit();
        retire();
        if (retired != built)
            return false;
        state = COMMIT_FLUSH;
        ticket = 0;
        return true;
    case COMMIT_FLUSH:
        if ((!ticket && !flush()) || !flushed())
            return false;
        finish(t);
        state = IDLE;
        cache_wake();
        return true;
    case HOMING:
        if (!homed()) {
            // Nothing left to write: the running transaction changed the rest again.
            if (!cache_push(SIZE_MAX, true)) {
                journal.wanted = journal.running->tid;
                commit_first = true;
                state = IDLE;
                return journal.running->count && !journal.handles;
            }
            return false;
        }
        state = HOME_FLUSH;
        ticket = 0;
        return true;
    case HOME_FLUSH:
        if ((!ticket && !flush()) || !flushed() || disk_full())
            return false;
        write_super();
        state = SUPER_WRITE;
        return false;
    case SUPER_WRITE:
        if (flying)
            return false;
        state = SUPER_FLUSH;
        ticket = 0;
        return true;
    case SUPER_FLUSH:
        if ((!ticket && !flush()) || !flushed())
            return false;
        journal.tail = new_tail == journal.running->tid ? journal.head : history[new_tail % LOG_HISTORY].start;
        journal.tail_tid = new_tail;
        journal.crowded = false;
        state = IDLE;
        cache_wake();
        return true;
    }
    return false;
}

void journal_step(void)
{
    static bool stepping;
    if (stepping || !journal.active)
        return;
    stepping = true;
    while (journal.active && advance_state())
        ;
    stepping = false;
    disk_kick();
}
