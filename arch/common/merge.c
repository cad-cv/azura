// Leaves of merged pages for kernel/ksm.c: user_share points a leaf at a
// common frame, user_alone gives it a frame of its own again.
#include <kernel/vfs.h>
#include <kernel/smp.h>
#include <kernel/swap.h>
#include "tables.h"

// The frame behind va if it could be merged, else 0.
uintptr_t user_mergeable(struct space *s, uintptr_t va)
{
    uint64_t e = peek(s, va);
    uintptr_t pa = e & ADDR;
    bool plain = (e & 1) && !pte_exec(e) && !(e & (FILEPG | SHARED | GUARD));
    return plain && pa != physical(zero_page) && page_plain(pa) ? pa : 0;
}

// The caller stopped the other CPUs. pa may be the frame that is there.
void user_share(struct space *s, uintptr_t va, uintptr_t pa, unsigned prot)
{
    uint64_t *slot = walk(s, va, false);
    uintptr_t old = *slot & ADDR;
    *slot = pte_seal(*slot & ~(ADDR | HOT)) | pa | (prot & 2 ? COW : 0);
    if (old != pa) {
        page_get(pa);
        page_put(old);
    }
}

bool user_alone(struct space *s, uintptr_t va, unsigned prot)
{
    uintptr_t pa = frame_alloc();
    if (!pa)
        return false;
    cpu_quiesce_range(s->root, va, va + PAGE_SIZE);
    uint64_t *slot = walk(s, va, false), guard = *slot & GUARD;
    uintptr_t old = *slot & ADDR;
    page_copy(direct(pa), direct(old));
    if (prot & 4) {
        clean_code(pa);
        publish_code();
    }
    *slot = guard ? pte_seal(leaf(pa, prot)) | GUARD | COW : leaf(pa, prot);
    page_put(old);
    return true;
}
