// Slots of the block cache, in chunks that exist only once they are needed. A
// buffer never moves. cache_slot finds one by number. slot_put records a slot
// in a set and slot_next finds the next one, skipping chunks without any.
#pragma once
#include <kernel/summary.h>
#include "cache.h"

#define CHUNK 512u

// LOOSE has all resident frames that nobody else references, and maybe others. ACTIVE are dirty,
// being written, mapped writable or part of a transaction, and stay for now.
enum slots { LOOSE, ACTIVE, MAPPED, SETS };

struct chunk {
    struct buffer v[CHUNK];
    struct buffer *heads[CHUNK]; // more buckets for the hash table
};

#define CHUNK_PAGES ((sizeof(struct chunk) + PAGE_SIZE - 1) / PAGE_SIZE)
_Static_assert(sizeof(struct buffer) == 80, "a chunk fills its 11 pages");

extern struct shelf {
    struct chunk *chunk;
    uint64_t set[SETS][CHUNK / 64];
} *cache_shelf;
extern struct summary cache_sets[SETS]; // chunks with a slot in the set
#define NO_SLOT (~0u)

static inline struct buffer *cache_slot(unsigned i)
{
    return &cache_shelf[i / CHUNK].chunk->v[i % CHUNK];
}

static inline bool slot_has(enum slots set, unsigned i)
{
    return cache_shelf[i / CHUNK].set[set][i % CHUNK / 64] >> (i % 64) & 1;
}

static inline void slot_put(enum slots set, unsigned i, bool on)
{
    uint64_t *words = cache_shelf[i / CHUNK].set[set], *word = &words[i % CHUNK / 64], bit = 1UL << (i % 64);
    if (!(*word & bit) == !on)
        return;
    *word ^= bit;
    if (on) {
        summary_set(&cache_sets[set], i / CHUNK);
        return;
    }
    for (unsigned w = 0; w < CHUNK / 64; w++)
        if (words[w])
            return;
    summary_clear(&cache_sets[set], i / CHUNK);
}

// First slot at or after i that is in the set, and not in ACTIVE if idle.
static inline unsigned slot_next(enum slots set, unsigned i, bool idle)
{
    for (size_t c = i / CHUNK; (c = summary_next(&cache_sets[set], c)) != SUMMARY_NONE; c++) {
        struct shelf *s = &cache_shelf[c];
        unsigned from = c == i / CHUNK ? i % CHUNK : 0;
        for (unsigned w = from / 64; w < CHUNK / 64; w++) {
            uint64_t bits = s->set[set][w] & ~(idle ? s->set[ACTIVE][w] : 0);
            if (w == from / 64)
                bits &= ~0UL << (from % 64);
            if (bits)
                return c * CHUNK + w * 64 + __builtin_ctzl(bits);
        }
    }
    return NO_SLOT;
}
