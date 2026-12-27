// Buffer cache internals shared by kernel/cache.c, writeback.c and disk_io.c.
// buffer_get returns a resident block, buffer_mark records a modification.
#pragma once
#include "ext4.h"

struct buffer {
    size_t block; // NOWHERE if the slot is free
    struct buffer *next;
    size_t age, epoch; // epoch: when the oldest change that is not on its way was made
    char *page;
    unsigned slot, older, newer; // neighbors in a queue of dirty blocks, slot plus one
    unsigned before, after; // the same among dirty blocks of a range, see writeback.c
    bool dirty, failed, mapped, coded; // coded: instruction cache is current
    bool logged; // left the last queue for a transaction
    unsigned char io, queue; // 0, READING or WRITING; enum queue
    // Journal state of a metadata block. tid: changed by that transaction, not
    // committed yet. ckpt: committed there, but not written home yet.
    unsigned tid, ckpt;
};

enum { READING = 1, WRITING };

#define NOWHERE SIZE_MAX

// Dirty blocks, oldest first. HOME has committed metadata, FAILED waits until
// somebody was told about the error.
enum queue { CLEAN, DATA, HOME, FAILED, QUEUES };

int buffer_get(struct task *, size_t block, struct buffer **, bool blank, unsigned ahead);
struct buffer *buffer_find(size_t block);
int cache_prefetch(size_t block, unsigned count);
void buffer_mark(struct buffer *);
void cache_throttle(void);
struct buffer *frame_owner(char *page); // NULL if not a cached block
void buffer_touch(struct buffer *);
bool cache_room(unsigned count); // Are that many frames evictable?
bool buffer_idle(struct buffer *);

// Shared by the block cache and its write-back policy.
extern struct cache_state {
    unsigned dirty, writing, failures; // blocks, requests, failed blocks
    size_t epoch, flushes, flush_failed;
    bool flushing;
} cache;

extern unsigned cache_most; // slots there may be
void cache_track(struct buffer *);
bool cache_flying(size_t since, bool home); // are such blocks being written?
void buffer_requeue(struct buffer *); // failed or ckpt changed while it is dirty
bool cache_retry(void); // forget one error, false if there is none
void cache_submit(enum operation, struct buffer **, unsigned count);
int cache_wait(struct task *);
void write_run(struct buffer *);
void writeback(unsigned reserve);
int cache_writeout(size_t block, unsigned count);
void buffer_clean(struct buffer *);
// For swap: sync and the journal do not wait for these.
void cache_bypass(enum operation, size_t block, void *const *pages, unsigned count, void (*done)(void *, bool), void *);
void cache_write_raw(size_t block, void *const *pages, unsigned count, void (*done)(void *, bool), void *);
bool cache_push(size_t since, bool home); // true while such blocks remain
void cache_wake(void);
void cache_discard(size_t start, size_t count); // freed blocks need no write
void cache_disown(void);

// For sharers of the kernel lock, who look blocks up without a lock. cache_lock
// excludes them from each other in the queues, the sets and the hash table.
// They add blocks, and remove only file data that nobody can reach any more.
extern struct spin cache_lock;
struct buffer *buffer_sure(size_t block); // buffer_find for a sharer that must not miss it
struct buffer *buffer_ready(size_t block); // metadata, NULL if it may not change now
struct buffer *buffer_open(size_t block); // the same for file data
bool cache_stock(struct buffer **, unsigned count); // empty blocks with a frame each
void cache_unstock(struct buffer **, unsigned count);
bool cache_place(struct buffer **, unsigned count); // block is set. False if old contents are in the way
void cache_dirty(struct buffer *); // buffer_mark
bool cache_mine(size_t start, size_t count); // cache_dead may have them
void cache_dead(size_t start, size_t count); // their file is gone
bool cache_full_of_dirt(void); // cache_throttle would start to work
struct lot;
void cache_fold(struct lot *); // for the holder of the kernel lock
// From kernel/cache.c, with cache_lock held.
void buffer_discard(struct buffer *);
struct buffer **cache_bucket(size_t block);
void cache_loosen(unsigned slot, bool on);
void cache_joined(unsigned slot); // a block of a lot is counted from now on, with cache_lock
void cache_unjoined(unsigned slot); // it goes without that
void cache_unlink(struct buffer *); // from the hash table
void cache_remove(struct buffer *);
void cache_vacate(struct buffer *);
void cache_own(struct buffer *);
struct buffer *cache_empty_slot(void);
bool cache_tight(void);
size_t cache_age(void);
