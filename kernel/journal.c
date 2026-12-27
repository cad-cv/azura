// Transactions and handles. journal_start joins an operation to the running
// transaction, journal_log adds a changed metadata block and journal_sync
// waits until the operations before it are durable.
#include "journal.h"
#include <kernel/boot.h>
#include <kernel/smp.h>

struct journal journal;
static struct transaction transactions[2];
static unsigned begun[2], steps; // blocks and revokes as this operation started

static bool empty(struct transaction *t)
{
    return !t->count && !t->revokes;
}

static bool holding(struct transaction *t)
{
    return t && t->freed.groups;
}

int journal_start(void)
{
    if (!ext_writable)
        return disk_blocks ? -EROFS : -EIO;
    // One operation runs at a time, so this is a step of it, such as a new
    // block for a mapping that a truncate moved. The outer one made room.
    if (journal.handles) {
        journal.handles++;
        return 0;
    }
    while (journal.active && !journal_room()) {
        journal_step();
        if (journal_room())
            break;
        cache_wait(NULL);
    }
    // An abort while waiting turns the volume read-only.
    if (!ext_writable)
        return -EIO;
    journal.handles++;
    steps = 0;
    if (journal.active) {
        begun[0] = journal.running->count;
        begun[1] = journal.running->revokes;
    }
    return 0;
}

// Has this operation used up half of what it may add to the transaction?
// Without a journal it should give others a chance to write blocks back.
bool journal_spent(void)
{
    if (!journal.active)
        return ++steps > 1000;
    return journal.running->count - begun[0] > journal.credits / 2 ||
           journal.running->revokes - begun[1] > journal.credits / 2;
}

static void commit_and_wait(void)
{
    unsigned tid = empty(journal.running) ? journal.committing->tid : journal.running->tid;
    journal.wanted = tid;
    while (journal.active && (int)(journal.committed - tid) < 0) {
        journal_step();
        if (journal.active && (int)(journal.committed - tid) < 0)
            cache_wait(NULL);
    }
}

bool journal_stop(int err, bool *again)
{
    if (--journal.handles)
        return false;
    // Blocks that wait for a commit come free no more after an abort. That is no
    // full disk, so try again and let journal_start tell the error.
    if (!journal.active)
        return err == -ENOSPC && journal.aborted && !*again && (*again = true);
    // Commit early if much of the free space waits for it.
    if (journal.running->count >= journal.limit || journal.running->freed.count > ext_spare.blocks / 2)
        journal.wanted = journal.running->tid;
    if (err == -ENOSPC && !*again && (holding(journal.running) || holding(journal.committing))) {
        *again = true;
        commit_and_wait();
        return ext_writable || journal.aborted;
    }
    journal_step();
    return false;
}

static void enter(struct transaction *t, struct buffer *b)
{
    if (empty(t))
        t->opened = monotonic_ns();
    b->tid = t->tid;
    t->list[t->count++] = b;
    buffer_clean(b);
}

// Other sharers may log the same block. Once is enough, since it is copied for
// the log after the last of them. Whoever sees the tid here relies on somebody
// whose share also ends before that. journal_shared made sure of the room.
static struct spin list_lock __attribute__((aligned(64)));

void journal_add(struct buffer *b)
{
    struct transaction *t = journal.running;
    if (__atomic_load_n(&b->tid, __ATOMIC_RELAXED) == t->tid)
        return;
    spin_lock(&list_lock, RANK_JOURNAL);
    if (b->tid != t->tid) {
        spin_lock(&cache_lock, RANK_CACHE);
        enter(t, b);
        spin_unlock(&cache_lock);
    }
    spin_unlock(&list_lock);
}

// The caller changed this block and still holds it. It may not go to its
// place on disk before the transaction is durable in the log.
void journal_log(struct buffer *b)
{
    struct transaction *t = journal.running;
    if (!journal.active) {
        // After an abort the change must not reach the disk. The log still has
        // the last committed version of this block.
        if (journal.aborted)
            buffer_clean(b);
        else
            buffer_mark(b);
        return;
    }
    if (b->tid == t->tid)
        return;
    if (t->count == LOG_LIST) {
        journal_abort("transaction overflow");
        return;
    }
    enter(t, b);
}

// A freed metadata block may come back as file data, which is not logged.
// Recovery must then ignore older copies of it.
void journal_revoke(size_t block)
{
    struct transaction *t = journal.running;
    if (!journal.active)
        return;
    // An older version on its way home, or still in the commit before this one,
    // stops mattering now. The buffer must not carry it into the next use.
    struct buffer *b = buffer_find(block);
    if (b && (b->ckpt || b->tid))
        journal_log(b);
    if (!(t->revokes % LOG_REVOKES)) {
        uintptr_t pa = alloc_pages(1);
        if (!pa) {
            journal_abort("no memory for a revoke block");
            return;
        }
        byte *page = direct(pa);
        memset(page, 0, PAGE_SIZE);
        *revoke_next(page) = t->revoked;
        t->revoked = page;
    }
    if (empty(t))
        t->opened = monotonic_ns();
    unsigned at = t->revokes++ % LOG_REVOKES, size = revoke_size();
    putbig(t->revoked + 12 + (at + 1) * size, block);
    if (size == 8)
        putbig(t->revoked + 8 + (at + 1) * size, block >> 32);
}

bool journal_freeable(size_t start, size_t count)
{
    struct freed *f = &journal.running->freed;
    for (size_t group = start / bpg; group <= (start + count - 1) / bpg; group++)
        if (!f->group[group])
            return false; // the ordinary path gets it a page
    return true;
}

// The bits of a group are under the lock of the group for sharers.
void journal_freed(size_t start, size_t count)
{
    if (!journal.active)
        return;
    struct freed *f = &journal.running->freed;
    if (cpu_alone())
        f->count += count;
    else
        __atomic_fetch_add(&f->count, count, __ATOMIC_RELAXED);
    for (size_t i = start, stop; i < start + count; i = stop) {
        unsigned group = i / bpg, bit = i % bpg;
        stop = (i | 63) + 1 < start + count ? (i | 63) + 1 : start + count; // bpg is a multiple of 64
        if (!f->group[group]) {
            uintptr_t pa = alloc_pages(1);
            if (!pa) {
                journal_abort("no memory for freed blocks");
                return;
            }
            f->group[group] = memset(direct(pa), 0, PAGE_SIZE);
            f->used[f->groups++] = group;
        }
        f->group[group][bit / 64] |= ~0UL >> (64 - (stop - i)) << (bit % 64);
    }
}

bool freed_has(const struct freed *f, size_t block)
{
    const uint64_t *map = f->group[block / bpg];
    return map && map[block % bpg / 64] >> (block % bpg % 64) & 1;
}

void freed_clear(struct freed *f)
{
    while (f->groups) {
        uint64_t **map = &f->group[f->used[--f->groups]];
        free_pages(physical(*map), 1);
        *map = NULL;
    }
    f->count = 0;
}

// bit is the first block of a group plus whole words.
uint64_t journal_held(size_t bit)
{
    uint64_t bits = 0;
    struct transaction *all[] = {journal.running, journal.committing};
    for (unsigned i = 0; journal.active && i < 2; i++) {
        const uint64_t *map = holding(all[i]) ? all[i]->freed.group[bit / bpg] : NULL;
        bits |= map ? map[bit % bpg / 64] : 0;
    }
    return bits;
}

void journal_expire(uint64_t now)
{
    if (!journal.active)
        return;
    struct transaction *t = journal.running;
    if (!empty(t) && now - t->opened >= 5000000000UL)
        journal.wanted = t->tid;
    journal_step();
}

// progress holds LOGGED plus the transaction to wait for. MORE asks for a
// plain sync afterwards, because newer file data is not part of that commit.
#define LOGGED (1UL << 62)
#define MORE (1UL << 61)

int journal_sync(struct task *t)
{
    if (journal.aborted) // something is lost, even with nothing left to commit
        return -EIO;
    size_t local = 0, *progress = t ? &t->progress : &local;
    if (!*progress) {
        if (!empty(journal.running)) {
            journal.wanted = journal.running->tid;
            *progress = LOGGED | journal.wanted;
        } else if (journal.committing)
            *progress = LOGGED | MORE | journal.committing->tid;
    }
    while (*progress & LOGGED) {
        if (!journal.active)
            return -EIO;
        if ((int)(journal.committed - (unsigned)*progress) >= 0) {
            bool more = *progress & MORE;
            *progress = 0;
            if (!more)
                return cache.failures ? -EIO : 1;
            break;
        }
        journal_step();
        if (journal.active && (int)(journal.committed - (unsigned)*progress) < 0) {
            int err = cache_wait(t);
            if (err)
                return err;
        }
    }
    return 0; // The rest is an ordinary flush of file data.
}

// Called with the volume recovered and still read-only.
int journal_open(void)
{
    size_t groups = (blocks - 1) / bpg + 1;
    journal.pages = (groups * (sizeof(uint64_t *) + sizeof(unsigned)) + PAGE_SIZE - 1) / PAGE_SIZE;
    for (unsigned i = 0; i < 2; i++) {
        uintptr_t pa = alloc_pages(journal.pages);
        if (!pa) {
            if (i)
                free_pages(physical(transactions[0].freed.group), journal.pages);
            return -ENOMEM;
        }
        memset(direct(pa), 0, journal.pages * PAGE_SIZE);
        transactions[i] = (struct transaction){
            .freed = {.group = direct(pa), .used = (unsigned *)((uint64_t **)direct(pa) + groups)}};
    }
    unsigned tid = big(journal.super + 24);
    if (!tid)
        tid = 1; // Zero marks blocks outside any transaction.
    transactions[0].tid = tid;
    journal.running = &transactions[0];
    journal.committing = NULL;
    journal.spare = &transactions[1];
    journal.committed = journal.wanted = tid - 1;
    journal.tail_tid = tid;
    journal.head = journal.tail = journal.first;
    journal.handles = journal.copied = 0;
    journal.closing = journal.crowded = journal.aborted = false;
    unsigned size = journal.last - journal.first;
    journal.limit = size / 4 < 1024 ? size / 4 : 1024;
    journal.credits = size / 3 < 1700 ? size / 3 : 1700;
    if (!engine_open()) {
        journal_forget();
        return -ENOMEM;
    }
    // Every new log holds revoke records sooner or later. mkfs leaves that out.
    if (big(journal.super + 4) == SUPER_V2)
        putbig(journal.super + 40, journal.incompat |= HAS_REVOKE | (blocks >> 32 ? HAS_64BIT : 0));
    else if (blocks >> 32) {
        klog(KERN_ERR, "[ext4] the journal is too old for this volume");
        journal_forget();
        return -EINVAL;
    }
    // An empty log that starts here lets the first commit stand on its own.
    journal_superblock(journal.first, tid);
    byte *page = block_hold(journal_block(0, NULL), true);
    if (!page) {
        journal_forget();
        return -EIO;
    }
    memcpy(page, journal.super, PAGE_SIZE);
    block_put(page, true);
    int err = cache_sync(NULL);
    if (err) {
        journal_forget();
        return err;
    }
    journal.active = true;
    return 0;
}

// Commit, write everything to its place and mark the log empty.
int journal_close(void)
{
    journal.closing = true;
    if (!empty(journal.running))
        journal.wanted = journal.running->tid;
    while (journal.active && (!engine_idle() || !empty(journal.running) || journal.tail != journal.head)) {
        journal_step();
        if (journal.active && !engine_idle())
            cache_wait(NULL);
    }
    if (!journal.active)
        return -EIO;
    unsigned tid = journal.running->tid;
    journal_forget();
    journal_superblock(0, tid);
    byte *page = block_hold(journal_block(0, NULL), true);
    if (!page)
        return -EIO;
    memcpy(page, journal.super, PAGE_SIZE);
    block_put(page, true);
    return cache_sync(NULL);
}

// Release the memory of a closed or aborted journal. After an abort, drop
// cached metadata that never became durable.
void journal_forget(void)
{
    if (journal.running) {
        for (unsigned i = 0; i < 2; i++) {
            struct transaction *t = &transactions[i];
            while (t->revoked) {
                byte *next = *revoke_next(t->revoked);
                free_pages(physical(t->revoked), 1);
                t->revoked = next;
            }
            if (t->freed.group) {
                freed_clear(&t->freed);
                free_pages(physical(t->freed.group), journal.pages);
            }
            t->freed.group = NULL;
        }
        engine_close();
    }
    if (journal.aborted)
        cache_disown();
    journal.active = false;
    journal.running = journal.committing = NULL;
}
