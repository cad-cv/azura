// 2 MiB blocks of private anonymous memory. Every frame of a block counts its
// own references, and the space keeps one spare table per block in s->spares,
// so a split needs no memory and cannot fail.
#include <kernel/vfs.h>
#include <kernel/smp.h>
#include "tables.h"

void spare_put(struct space *s, uintptr_t pa)
{
    *(uintptr_t *)direct(pa) = s->spares;
    s->spares = pa;
}

uintptr_t spare_take(struct space *s)
{
    uintptr_t pa = s->spares;
    s->spares = *(uintptr_t *)direct(pa);
    return pa;
}

// The level 2 entry of va, NULL if its table is absent.
uint64_t *middle(struct space *s, uintptr_t va, bool create)
{
    uint64_t *table = direct(s->root), *slot = &table[va >> 30 & 511];
    if (!s->root || va >= USER_TOP)
        return NULL;
    if (!*slot) {
        uintptr_t page = create ? alloc_pages(1) : 0;
        if (!page)
            return NULL;
        page_zero(direct(page));
        sync_stores();
        *slot = page | TABLE;
    }
    if (create) {
        s->parts |= table_part(va >> 30);
        *slot |= table_part(va >> 21 & 511);
    }
    return (uint64_t *)direct(*slot & ADDR) + (va >> 21 & 511);
}

bool user_hollow(struct space *s, uintptr_t va)
{
    uint64_t *slot = middle(s, va, false);
    return !slot || !*slot;
}

// Consumes the block of frames on success.
bool user_block_map(struct space *s, uintptr_t va, uintptr_t pa, unsigned prot)
{
    uint64_t *slot = middle(s, va, true);
    uintptr_t table = slot && !*slot ? alloc_pages(1) : 0;
    if (!table)
        return false;
    spare_put(s, table);
    sync_stores();
    *slot = pte_block(leaf(pa, prot));
    s->blocks++;
    return true;
}

// The frames are gone or have other owners now.
void block_drop(struct space *s)
{
    s->blocks--;
    page_put(spare_take(s));
}

void block_split(struct space *s, uint64_t *slot, uintptr_t va)
{
    va &= ~(HUGE_SIZE - 1);
    cpu_quiesce_range(s->root, va, va + HUGE_SIZE);
    uint64_t e = pte_unblock(*slot);
    uintptr_t table = spare_take(s);
    uint64_t *to = direct(table);
    for (unsigned i = 0; i < 512; i++)
        to[i] = e + i * PAGE_SIZE;
    sync_stores();
    *slot = table | TABLE | TABLE_ALL;
    s->blocks--;
}

// The first store after a fork. False if someone else still has a page of it.
bool block_reuse(struct space *s, uint64_t *slot, uintptr_t va)
{
    if (!huge_sole(*slot & ADDR))
        return false;
    va &= ~(HUGE_SIZE - 1);
    cpu_quiesce_range(s->root, va, va + HUGE_SIZE);
    *slot = pte_open(*slot & ~(COW | GUARD)) | AF;
    return true;
}
