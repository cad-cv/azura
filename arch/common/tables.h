// User page tables: three levels of 512 entries for 39 bits of address, on top
// of the descriptors in arch/pte.h.
#pragma once
#include <kernel/user.h>
#include <arch/pte.h>

uint64_t *walk(struct space *, uintptr_t va, bool create);
void user_root_free(struct space *);
// block.c
uint64_t *middle(struct space *, uintptr_t va, bool create);
void spare_put(struct space *, uintptr_t pa);
uintptr_t spare_take(struct space *);
void block_split(struct space *, uint64_t *slot, uintptr_t va);
void block_drop(struct space *);
bool block_reuse(struct space *, uint64_t *slot, uintptr_t va);
uint64_t peek(struct space *, uintptr_t va); // like the leaf, also within a block
uint64_t *user_force(struct space *, uintptr_t va);
uint64_t leaf(uintptr_t pa, unsigned prot);

// Visit the entries in use, p points at each of them.
#define TABLE_EACH(p, table, descriptor)                                                      \
    for (unsigned parts_ = table_parts(descriptor); parts_; parts_ &= parts_ - 1)             \
        for (uint64_t *p = (table) + 32 * __builtin_ctz(parts_), *end_ = p + 32; p < end_; p++) \
            if (*p)
