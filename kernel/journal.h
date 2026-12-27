// jbd2 journal of the mounted ext4 volume. kernel/journal.c holds transactions
// and handles, journal_commit.c the commit and checkpoint engine and
// journal_replay.c the on-disk format, mapping and recovery.
#pragma once
#include "cache.h"

#define JOURNAL_MAGIC 0xc03b3998u
#define LOG_LIST 4096 // most blocks in one transaction
#define LOG_REVOKES 500 // entries used per revoke block, up to 8 bytes each
#define LOG_HISTORY 1024 // most transactions between tail and head

enum { DESCRIPTOR = 1, COMMIT, SUPER_V1, SUPER_V2, REVOKE };

enum { HAS_REVOKE = 1, HAS_64BIT = 2, HAS_ASYNC = 4, HAS_CSUM2 = 8, HAS_CSUM3 = 16 };

enum { TAG_ESCAPE = 1, TAG_SAME_UUID = 2, TAG_LAST = 8 };

// One bit per volume block freed by a transaction. Nobody may reuse such a
// block before the commit, or a crash would bring back a file with foreign data.
// The bits of a group lie in pages of their own, only while there are any.
struct freed {
    uint64_t **group;
    unsigned *used, groups; // which ones have a page
    size_t count;
};

struct transaction {
    unsigned tid, count, revokes;
    struct buffer *list[LOG_LIST];
    byte *revoked; // chained revoke blocks, see revoke_next
    struct freed freed;
    uint64_t opened;
    size_t epoch; // data dirtied up to here goes first
};

struct log_run {
    size_t start;
    unsigned logical, count;
};

extern struct journal {
    bool active; // the volume is writable and has a journal
    bool aborted; // an I/O error ended this mount
    unsigned handles, wanted, committed; // committed and wanted are tids
    struct transaction *running, *committing, *spare;
    unsigned copied; // blocks of committing already copied for the log
    bool closing, crowded; // empty the log, or make room in it
    // Log geometry, in blocks of the journal inode.
    unsigned first, last, head, tail, tail_tid, incompat;
    unsigned limit, credits; // blocks per transaction and per operation
    struct log_run *runs;
    unsigned run_count;
    uint32_t seed;
    byte *super; // image of the journal superblock
    size_t pages; // size of the lists in one struct freed
} journal;

// Handles. Every metadata change happens between journal_start and
// journal_stop, and one transaction commits all of an operation or nothing.
int journal_start(void);
bool journal_stop(int err, bool *again); // true: space came back, try once more
bool journal_spent(void); // go on in another transaction
void journal_log(struct buffer *);
void journal_revoke(size_t block);
void journal_freed(size_t start, size_t count);
bool freed_has(const struct freed *, size_t block);
void freed_clear(struct freed *);
uint64_t journal_held(size_t bit); // the 64 blocks from here, freed but not reusable
// A sharer of the kernel lock is inside a transaction as a whole, since nothing
// commits before its share ends. It changes at most SHARER_CREDITS blocks.
#define SHARER_CREDITS 24
bool journal_shared(void); // it may begin now
void journal_add(struct buffer *); // its journal_log
bool journal_freeable(size_t start, size_t count); // journal_freed has room for that
int journal_sync(struct task *);
int journal_open(void);
int journal_close(void);
void journal_forget(void);
void journal_expire(uint64_t now);

// Engine. Steps run from completions, ticks and waiting tasks, never sleep.
void journal_step(void);
bool journal_room(void);
void journal_owe(struct buffer *, unsigned tid);
void journal_settle(struct buffer *, bool success);
void journal_abort(const char *why);
bool engine_open(void);
bool engine_idle(void);
void engine_close(void);

// Format.
int journal_load(unsigned ino); // 1 if it replayed transactions
void journal_unload(void);
size_t journal_block(unsigned logical, unsigned *run);
uint32_t crc32c(uint32_t, const void *, size_t);
void journal_seal(byte *block);
void journal_superblock(unsigned start, unsigned tid);

// Bytes of a block tag without its UUID. jbd2 pads version 2 tags by two.
static inline unsigned tag_size(void)
{
    if (journal.incompat & HAS_CSUM3)
        return 16;
    return 8 + (journal.incompat & HAS_64BIT ? 4 : 0) + (journal.incompat & HAS_CSUM2 ? 2 : 0);
}

static inline unsigned revoke_size(void)
{
    return journal.incompat & HAS_64BIT ? 8 : 4;
}

static inline unsigned big(const byte *p)
{
    return __builtin_bswap32(word(p));
}

static inline void putbig(byte *p, unsigned n)
{
    put32(p, __builtin_bswap32(n));
}

static inline byte **revoke_next(byte *page)
{
    return (byte **)(page + PAGE_SIZE - 16);
}
