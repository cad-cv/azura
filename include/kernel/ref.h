// Counts of owners that sharers of the kernel lock change next to each other.
// Only an owner adds one, so whoever finds itself alone stays alone.
#pragma once
#include <kernel/smp.h>

static inline void ref_get(unsigned *refs)
{
    if (cpu_alone())
        ++*refs;
    else
        __atomic_fetch_add(refs, 1, __ATOMIC_RELAXED);
}

// True if the caller was the last owner, which then is still counted: a sharer
// may have to leave the rest to share_later. The acquire half makes everything
// the others did visible before the object goes away.
static inline bool ref_drop(unsigned *refs)
{
    unsigned n = __atomic_load_n(refs, __ATOMIC_ACQUIRE);
    if (n != 1 && cpu_alone()) {
        --*refs;
        return false;
    }
    while (n != 1)
        if (__atomic_compare_exchange_n(refs, &n, n - 1, true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return false;
    return true;
}
