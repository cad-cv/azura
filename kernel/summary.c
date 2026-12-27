// Bitmaps with summaries: summary_next and summary_prev find a set bit in a
// few steps, whatever the size. The callers lock.
#include <kernel/summary.h>

void summary_init(struct summary *s, uint64_t *words, size_t bits)
{
    s->bits = bits;
    s->levels = 0;
    do {
        bits = (bits + 63) / 64;
        s->level[s->levels++] = words;
        words += bits;
    } while (bits > 1);
}

void summary_set(struct summary *s, size_t bit)
{
    for (unsigned l = 0; l < s->levels; l++, bit /= 64) {
        uint64_t *word = &s->level[l][bit / 64], old = *word;
        *word = old | 1UL << bit % 64;
        if (old)
            return;
    }
}

void summary_clear(struct summary *s, size_t bit)
{
    for (unsigned l = 0; l < s->levels; l++, bit /= 64)
        if (s->level[l][bit / 64] &= ~(1UL << bit % 64))
            return;
}

size_t summary_next(const struct summary *s, size_t from)
{
    unsigned l = 0;
    // Up until a word has a later bit.
    for (size_t bits = s->bits;; l++, from = from / 64 + 1, bits = (bits + 63) / 64) {
        if (l == s->levels || from >= bits)
            return SUMMARY_NONE;
        uint64_t rest = s->level[l][from / 64] >> from % 64;
        if (rest) {
            from += __builtin_ctzl(rest);
            break;
        }
    }
    while (l--)
        from = from * 64 + __builtin_ctzl(s->level[l][from]);
    return from;
}

size_t summary_prev(const struct summary *s, size_t below)
{
    if (below > s->bits)
        below = s->bits;
    unsigned l = 0;
    for (;; l++, below /= 64) {
        if (l == s->levels || !below)
            return SUMMARY_NONE;
        below--;
        uint64_t rest = s->level[l][below / 64] << (63 - below % 64);
        if (rest) {
            below -= __builtin_clzl(rest);
            break;
        }
    }
    while (l--)
        below = below * 64 + 63 - __builtin_clzl(s->level[l][below]);
    return below;
}
