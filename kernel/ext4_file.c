// Buffered write and allocation for holes and preallocated ranges.
// Stage a block before extending the file so a bad user address has no effect.
// ext_write allocates one append run and saves the inode once per call.
#include "journal.h"

static int prepare(struct inode *n, unsigned logical, byte **page, struct task *writer)
{
    size_t block;
    if (!ext_writable)
        return -EROFS;
    if (ext_block(n, logical, &block))
        return -EIO;
    if (writer && (writer->bad_buffer || disk_interrupted(writer)))
        return writer->bad_buffer ? -EFAULT : -EINTR;
    bool blank = !block;
    if (blank) {
        int err = ext_edit(n, &(size_t){logical}, logical + 1, false);
        if (err)
            return err;
        region_zap(n, logical, logical + 1, false); // aliases of the hole
        if (ext_block(n, logical, &block) || !block)
            return -EIO;
    }
    *page = block_hold(block, blank);
    if (!*page)
        return -EIO;
    // A cold overwrite has no side effects yet. For a newly allocated block,
    // commit its staged bytes and inode together before returning a short count.
    if (!blank && writer && (writer->bad_buffer || disk_interrupted(writer))) {
        block_put(*page, false);
        return writer->bad_buffer ? -EFAULT : -EINTR;
    }
    return 0;
}

int ext_page(struct inode *n, unsigned logical, byte **page)
{
    return prepare(n, logical, page, NULL);
}

static int clear_tail(struct inode *, size_t);

static long write_part(struct task *t, struct inode *n, uintptr_t addr, size_t len, size_t pos, long *off,
                       const unsigned char *source, bool *full, bool *cold)
{
    static byte staging[PAGE_SIZE];
    size_t done = 0, old = (n->size + PAGE_SIZE - 1) / PAGE_SIZE;
    // Logical blocks from fresh to limit are allocated but hold stale data.
    size_t fresh = 0, limit = 0, last = (pos + len + PAGE_SIZE - 1) / PAGE_SIZE;
    int err = 0;
    while (done < len) {
        cache_throttle();
        if (t->bad_buffer) {
            err = -EFAULT;
            break;
        }
        size_t i = pos % PAGE_SIZE, count = PAGE_SIZE - i, logical = pos / PAGE_SIZE;
        if (count > len - done)
            count = len - done;
        if (source)
            memcpy(staging, source + done, count);
        else {
            err = copy_from_user(&t->proc->mm->space, staging, addr + done, count);
            *cold = err && copy_cold();
        }
        byte *page = NULL;
        if (!err && pos > n->size)
            err = clear_tail(n, n->size);
        if (!err && fresh == limit && last - logical > 1) {
            int run = ext_append(n, logical, last - logical);
            if (run > 0) {
                fresh = logical;
                limit = logical + run;
                if (logical < old)
                    region_zap(n, logical, limit, false);
            } else
                err = run;
        }
        if (!err && fresh < limit) {
            size_t block;
            if (t->bad_buffer || disk_interrupted(t))
                err = t->bad_buffer ? -EFAULT : -EINTR;
            else if (ext_block(n, logical, &block) || !block || !(page = block_hold(block, true)))
                err = -EIO;
            else
                fresh++;
        } else if (!err)
            err = prepare(n, logical, &page, t);
        if (err)
            break;
        memcpy(page + i, staging, count);
        block_put(page, true);
        done += count;
        pos += count;
        *off = pos;
        if (pos > n->size)
            n->size = pos;
    }
    // The run follows every other extent, so nothing else is trimmed.
    if (fresh < limit) {
        int lost = ext_trim(n, fresh);
        if (lost)
            return lost;
    }
    // The tree may have got more room for blocks that were not there then.
    if (!done) {
        int saved = ext_writable ? ext_store(n) : 0;
        return saved ? saved : err;
    }
    stamp(n, MODIFY | CHANGE);
    *full = err == -ENOSPC;
    int saved = ext_store(n);
    return saved ? saved : (long)done;
}

// One transaction per part, each leaving the inode consistent. Page faults on
// this file wait while its blocks change.
#define PART (256 * PAGE_SIZE)

long ext_write(struct task *t, struct inode *n, uintptr_t addr, size_t len, size_t pos, long *off,
               const unsigned char *source)
{
    size_t done = 0;
    unsigned tries = 0;
    if (pos >= UINT32_MAX * PAGE_SIZE || len > UINT32_MAX * PAGE_SIZE - pos)
        return -EFBIG;
    while (done < len) {
        size_t part = PART - pos % PAGE_SIZE;
        if (part > len - done)
            part = len - done;
        bool again = false, full = false, cold = false;
        long count;
        do {
            cache_throttle();
            count = journal_start();
            if (count)
                return done ? (long)done : count;
            struct inode *held = ext_busy;
            ext_busy = n;
            count = write_part(t, n, addr + done, part, pos, off, source ? source + done : NULL, &full, &cold);
            ext_busy = held;
        } while (journal_stop(count, &again));
        if (count > 0) {
            done += count;
            pos += count;
            tries = 0;
        }
        // Load the page that is missing here, between two transactions: the wait
        // may need a commit, and the page may belong to this very file.
        if (cold && tries++ < 16 && !fault_park(t, addr + done, PAGE_SIZE - (addr + done) % PAGE_SIZE, 1))
            continue;
        if (count <= 0)
            return done ? (long)done : count;
        // Out of space after some progress: the next round may wait for a commit.
        if ((size_t)count < part && !full)
            break;
    }
    return done;
}

// Shrinking frees reservations even beyond EOF. Zero both the old tail on
// growth and the new tail on shrink to hide stores outside a mapped file.
static int clear_tail(struct inode *n, size_t pos)
{
    if (!(pos % PAGE_SIZE))
        return 0;
    size_t block;
    if (ext_block(n, pos / PAGE_SIZE, &block))
        return -EIO;
    if (!block)
        return 0;
    byte *p = block_hold(block, false);
    if (!p)
        return -EIO;
    memset(p + pos % PAGE_SIZE, 0, PAGE_SIZE - pos % PAGE_SIZE);
    block_put(p, true);
    return 0;
}

// Returns 1 if ext_shorten has to free the rest.
int ext_truncate(struct inode *n, size_t size)
{
    if (!ext_writable)
        return -EROFS;
    if (size > UINT32_MAX * PAGE_SIZE)
        return -EFBIG;
    size_t pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    size_t old = (n->size + PAGE_SIZE - 1) / PAGE_SIZE;
    if (pages < old)
        region_zap(n, pages, SIZE_MAX, true);
    int err = size <= n->size ? ext_trim(n, pages) : 0;
    bool more = err == 1;
    if (!err || more)
        err = clear_tail(n, size < n->size ? size : n->size);
    if (!err && more)
        err = ext_mark(n);
    if (!err) {
        n->size = size;
        stamp(n, CHANGE | MODIFY);
    }
    int saved = ext_store(n);
    return err ? err : saved ? saved : more;
}

int ext_resize(struct inode *n, size_t size)
{
    struct inode *held = ext_busy;
    bool again = false;
    int err;
    ext_busy = n;
    while (!(err = journal_start())) {
        err = ext_truncate(n, size);
        if (!journal_stop(err, &again))
            break;
    }
    if (err == 1)
        err = ext_shorten(n, (n->size + PAGE_SIZE - 1) / PAGE_SIZE);
    ext_busy = held;
    return err;
}

// Back a hole that a shared mapping is about to write. Runs with the disk
// mutex and may sleep, so the caller holds the inode and checks its mapping
// again.
int ext_fill(struct inode *n, size_t pos)
{
    struct inode *held = ext_busy;
    bool again = false;
    int err;
    ext_busy = n;
    while (!(err = journal_start())) {
        byte *p;
        err = ext_page(n, pos / PAGE_SIZE, &p);
        if (!err)
            block_put(p, true);
        int saved = ext_writable ? ext_store(n) : 0;
        err = err ? err : saved;
        if (!journal_stop(err, &again))
            break;
    }
    ext_busy = held;
    return err;
}
