// A bitmap with summaries, for finding set bits among billions. Every bit of
// a level tells whether the word below it has any.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SUMMARY_LEVELS 6
#define SUMMARY_NONE ((size_t)-1)
#define SUMMARY_WORDS(bits) ((bits) / 63 + SUMMARY_LEVELS + 1) // enough for all levels
struct summary { uint64_t *level[SUMMARY_LEVELS]; unsigned levels; size_t bits; };

void summary_init(struct summary *, uint64_t *words, size_t bits); // all clear, in zeroed memory
void summary_set(struct summary *, size_t bit);
void summary_clear(struct summary *, size_t bit);
size_t summary_next(const struct summary *, size_t from);  // the first one at from or later
size_t summary_prev(const struct summary *, size_t below); // the last one before that
static inline bool summary_has(const struct summary *s, size_t bit)
{
    return s->level[0][bit / 64] >> bit % 64 & 1;
}
