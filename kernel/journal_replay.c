// On-disk side of the journal: journal_load maps the journal inode and checks
// its superblock, recover replays committed transactions after a crash.
// Knows revoke records, escaped blocks and checksum versions 2 and 3.
#include "journal.h"
#include <kernel/boot.h>
#include <arch/cpu.h>

uint32_t crc32c(uint32_t sum, const void *data, size_t len)
{
    const byte *p = data;
    for (; len >= 8; p += 8, len -= 8) {
        uint64_t v;
        memcpy(&v, p, 8);
        sum = crc32c_8(sum, v);
    }
    while (len--)
        sum = crc32c_1(sum, *p++);
    return sum;
}

static bool summed(void)
{
    return journal.incompat & (HAS_CSUM2 | HAS_CSUM3);
}

// Descriptor and revoke blocks end in a checksum of the whole block.
void journal_seal(byte *block)
{
    if (summed()) {
        put32(block + PAGE_SIZE - 4, 0);
        putbig(block + PAGE_SIZE - 4, crc32c(journal.seed, block, PAGE_SIZE));
    }
}

// Sum of a block with one zeroed word, compared with the stored one.
static bool sealed(byte *block, unsigned at)
{
    unsigned want = big(block + at);
    if (!summed())
        return true;
    put32(block + at, 0);
    unsigned sum = crc32c(journal.seed, block, PAGE_SIZE);
    putbig(block + at, want);
    return sum == want;
}

// Set start and sequence in the memory copy. Start zero means empty.
void journal_superblock(unsigned start, unsigned tid)
{
    byte *s = journal.super;
    putbig(s + 24, tid);
    putbig(s + 28, start);
    if (summed()) {
        put32(s + 252, 0);
        putbig(s + 252, crc32c(~0u, s, 1024));
    }
}

size_t journal_block(unsigned logical, unsigned *run)
{
    struct log_run *r = journal.runs;
    while (logical >= r->logical + r->count)
        r++;
    if (run)
        *run = r->logical + r->count - logical;
    return r->start + (logical - r->logical);
}

static int map_journal(unsigned ino, unsigned *size)
{
    byte *raw = ext_raw(ino);
    if (!raw)
        return -EIO;
    struct ext_inode x = {0};
    struct inode node = {.ino = ino, .ext = &x};
    memcpy(x.root, raw + 40, 60);
    unsigned count = word(raw + 4) / PAGE_SIZE, flags = word(raw + 32);
    bool good = (half(raw) & 0170000) == REG && (flags & 0x80000) && !word(raw + 108);
    block_put(raw, false);
    if (!good || count < 1024)
        return -EINVAL;
    *size = count;
    unsigned capacity = 0;
    journal.run_count = 0;
    for (unsigned pos = 0; pos < count;) {
        struct extent e;
        if (ext_find(&node, pos, &e, NULL, true) || !e.block)
            return -EINVAL;
        if (journal.run_count == capacity) {
            struct log_run *more = kmalloc((capacity = capacity ? capacity * 2 : 8) * sizeof *more);
            if (!more)
                return -ENOMEM;
            if (journal.runs)
                memcpy(more, journal.runs, journal.run_count * sizeof *more);
            kfree(journal.runs);
            journal.runs = more;
        }
        journal.runs[journal.run_count++] = (struct log_run){e.block, pos, e.run};
        pos += e.run;
    }
    return 0;
}

static byte *log_read(unsigned pos)
{
    return block_hold(journal_block(pos, NULL), false);
}

static unsigned next(unsigned pos)
{
    return ++pos == journal.last ? journal.first : pos;
}

// Latest transaction that revoked each block, in an open hash table.
static struct revoked {
    size_t block;
    unsigned tid;
} *revoked;

static unsigned revoked_size;

static struct revoked *find_revoked(size_t block)
{
    unsigned i = (unsigned)(block ^ block >> 32) * 2654435761u % revoked_size;
    while (revoked[i].block && revoked[i].block != block)
        i = (i + 1) % revoked_size;
    return &revoked[i];
}

struct tag {
    size_t block;
    unsigned flags, sum, size;
};

static struct tag read_tag(const byte *p)
{
    struct tag t = {.block = big(p), .size = tag_size()};
    if (journal.incompat & HAS_64BIT)
        t.block |= (size_t)big(p + 8) << 32;
    if (journal.incompat & HAS_CSUM3) {
        t.flags = big(p + 4);
        t.sum = big(p + 12);
    } else {
        t.flags = big(p + 4) & 0xffff;
        t.sum = big(p + 4) >> 16;
    }
    t.size += t.flags & TAG_SAME_UUID ? 0 : 16;
    return t;
}

static int replay_block(struct tag tag, unsigned pos, unsigned tid)
{
    if (tag.block >= blocks) // Block 0 holds the superblock.
        return -EINVAL;
    if (revoked_size) {
        struct revoked *r = find_revoked(tag.block);
        if (r->block && (int)(tid - r->tid) <= 0)
            return 0;
    }
    byte *from = log_read(pos);
    if (!from)
        return -EIO;
    unsigned seq = __builtin_bswap32(tid);
    if (summed()) {
        unsigned sum = crc32c(crc32c(journal.seed, &seq, 4), from, PAGE_SIZE);
        if (journal.incompat & HAS_CSUM3 ? sum != tag.sum : (sum & 0xffff) != tag.sum) {
            klog(KERN_ERR, "[ext4] journal checksum error, block %lu of transaction %u", tag.block, tid);
            block_put(from, false);
            return -EIO;
        }
    }
    byte *to = block_hold(tag.block, true);
    if (to) {
        memcpy(to, from, PAGE_SIZE);
        if (tag.flags & TAG_ESCAPE)
            putbig(to, JOURNAL_MAGIC);
        block_put(to, true);
    }
    block_put(from, false);
    cache_throttle();
    return to ? 1 : -EIO;
}

// Walk the log from the tail. SCAN finds the end, REVOKES collects revoke
// records and APPLY copies every block that was not revoked later.
enum pass { SCAN, REVOKES, APPLY };

static int walk(enum pass pass, unsigned *end, unsigned *count)
{
    unsigned pos = big(journal.super + 28), tid = big(journal.super + 24), used = 0;
    *count = 0;
    while ((pass == SCAN || tid != *end) && used < journal.last - journal.first) {
        byte *page = log_read(pos);
        if (!page)
            return -EIO;
        unsigned type = big(page + 4);
        int err = 0;
        if (big(page) != JOURNAL_MAGIC || big(page + 8) != tid) {
            block_put(page, false);
            break;
        }
        pos = next(pos);
        used++;
        bool intact = sealed(page, type == COMMIT ? 16 : PAGE_SIZE - 4);
        if (type == COMMIT) {
            block_put(page, false);
            if (!intact)
                break; // The crash hit while this block was being written.
            tid++;
            continue;
        }
        if ((type != DESCRIPTOR && type != REVOKE) || !intact) {
            block_put(page, false);
            break;
        }
        if (type == REVOKE) {
            unsigned size = revoke_size(), limit = big(page + 12);
            if (limit > PAGE_SIZE)
                err = -EINVAL;
            for (unsigned i = 16; !err && i + size <= limit; i += size) {
                ++*count;
                size_t block = big(page + i + size - 4) | (size == 8 ? (size_t)big(page + i) << 32 : 0);
                if (pass != REVOKES || !block)
                    continue;
                struct revoked *r = find_revoked(block);
                if (!r->block || (int)(tid - r->tid) > 0)
                    *r = (struct revoked){block, tid};
            }
        } else
            for (unsigned i = 12; !err && i + 8 <= PAGE_SIZE - (summed() ? 4 : 0);) {
                struct tag tag = read_tag(page + i);
                if (pass == APPLY) {
                    int done = replay_block(tag, pos, tid);
                    err = done < 0 ? done : 0;
                    *count += done > 0;
                }
                pos = next(pos);
                used++;
                i += tag.size;
                if (tag.flags & TAG_LAST)
                    break;
            }
        block_put(page, false);
        if (err)
            return err;
    }
    if (pass == SCAN)
        *end = tid;
    return 0;
}

static int recover(void)
{
    unsigned end, count, replayed = 0, first = big(journal.super + 24);
    int err = walk(SCAN, &end, &count);
    if (!err && count) {
        revoked_size = count * 2 + 1;
        revoked = kmalloc(revoked_size * sizeof *revoked);
        if (!revoked) {
            revoked_size = 0;
            return -ENOMEM;
        }
        memset(revoked, 0, revoked_size * sizeof *revoked);
        err = walk(REVOKES, &end, &count);
    }
    if (!err)
        err = walk(APPLY, &end, &replayed);
    kfree(revoked);
    revoked = NULL;
    revoked_size = 0;
    if (!err)
        err = cache_sync(NULL);
    if (err) {
        klog(KERN_ERR, "[ext4] journal recovery failed error=%d, run e2fsck", err);
        return err;
    }
    klog(KERN_INFO, "[ext4] journal recovered, transactions=%u blocks=%u", end - first, replayed);
    journal_superblock(0, end + 1);
    byte *page = block_hold(journal_block(0, NULL), true);
    if (!page)
        return -EIO;
    memcpy(page, journal.super, PAGE_SIZE);
    block_put(page, true);
    return cache_sync(NULL);
}

// Returns 1 if the log was replayed, so cached superblock values are stale.
int journal_load(unsigned ino)
{
    unsigned size = 0;
    journal_unload();
    int err = map_journal(ino, &size);
    uintptr_t pa = err ? 0 : alloc_pages(1);
    if (!err && !pa)
        err = -ENOMEM;
    if (!err) {
        journal.super = direct(pa);
        err = block_copy(journal_block(0, NULL), 0, journal.super, PAGE_SIZE, 0);
    }
    byte *s = journal.super;
    if (!err) {
        unsigned type = big(s + 4);
        journal.incompat = type == SUPER_V2 ? big(s + 40) : 0;
        journal.first = big(s + 20);
        journal.last = big(s + 16);
        journal.seed = crc32c(~0u, s + 48, 16);
        if (big(s) != JOURNAL_MAGIC || (type != SUPER_V1 && type != SUPER_V2) || big(s + 12) != PAGE_SIZE ||
            journal.last > size || !journal.first || journal.last < journal.first + 512 || (journal.incompat & ~31u) ||
            (type == SUPER_V2 && big(s + 44)) || big(s + 28) >= journal.last ||
            (summed() && (journal.incompat & 24) == 24))
            err = -EINVAL;
        if (!err && summed()) {
            unsigned want = big(s + 252);
            put32(s + 252, 0);
            if (s[80] != 4 || crc32c(~0u, s, 1024) != want)
                err = -EINVAL;
            putbig(s + 252, want);
        }
    }
    if (!err && big(s + 28)) {
        err = recover();
        if (!err)
            err = 1;
    }
    if (err < 0) {
        klog(KERN_ERR, "[ext4] unusable journal inode=%u error=%d", ino, err);
        journal_unload();
    } else if (big(s + 32)) {
        // The last user met an I/O error. Stay read-only until e2fsck looked.
        klog(KERN_WARN, "[ext4] journal records error %d, run e2fsck", (int)big(s + 32));
        journal_unload();
        return -EROFS;
    }
    return err;
}

void journal_unload(void)
{
    kfree(journal.runs);
    if (journal.super)
        free_pages(physical(journal.super), 1);
    journal = (struct journal){0};
}
