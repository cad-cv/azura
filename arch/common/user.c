// User tables: walk, user_map, user_protect, user_zap, user_move and COW.
// space_copy duplicates tables and shares leaves until cow_write.
#include <kernel/vfs.h>
#include <kernel/driver.h>
#include <kernel/smp.h>
#include <kernel/swap.h>
#include "tables.h"

// Leaves cache what regions describe. An absent leaf means "ask the region".
#define HOT_PAGES 12 // copied by fork itself, most of them below the stack
#define STACK_HOT 4
#define SPARE_PAGES 16384 // free pages from which fork copies any

static uintptr_t fresh_page(void)
{
    uintptr_t pa = alloc_pages(1);
    if (pa)
        page_zero(direct(pa));
    return pa;
}

struct layout no_layout; // of an empty space
// All others. Every program that starts comes here twice, so CPUs share little.
#define LISTS 32
static struct { struct spin lock; struct layout *first; } __attribute__((aligned(64))) lists[LISTS];

struct layout *layout_next(struct layout *l)
{
    if (l && l->next)
        return l->next;
    for (unsigned part = l ? l->part + 1 : 0; part < LISTS; part++)
        if (lists[part].first)
            return lists[part].first;
    return NULL;
}

// Whoever frees a leaf table calls this, see walk.
void user_forget(struct space *s)
{
    if (s->root)
        layout_of(s->root)->last.table = NULL;
}

void space_lock(struct space *s)
{
    spin_lock(&layout_of(s->root)->lock, RANK_SPACE);
}

void space_unlock(struct space *s)
{
    struct layout *l = layout_of(s->root);
    if (l->changing)
        __atomic_store_n(&l->changing, 0, __ATOMIC_RELEASE); // the tables come first
    spin_unlock(&l->lock);
}

// A space that only this CPU knows counts as locked by it, so that a sharer
// needs no second lock of the same rank.
void space_own(struct space *s, bool on)
{
    struct layout *l = layout_of(s->root);
    l->changing = 0;
    l->lock.held = on ? this_cpu()->id + 1 : 0;
}

// With create the caller is going to fill the leaf.
uint64_t *walk(struct space *s, uintptr_t va, bool create)
{
    if (!s->root || va >= USER_TOP)
        return NULL;
    size_t index = (va >> 12) & 511;
    struct layout *l = layout_of(s->root);
    if (l->last.table && l->last.span == va >> 21) {
        if (create)
            *l->last.parent |= table_part(index);
        return &l->last.table[index];
    }
    uint64_t *table = direct(s->root), *slot = NULL;
    if (create)
        s->parts |= table_part(va >> 30);
    for (unsigned shift = 30; shift > 12; shift -= 9) {
        slot = &table[(va >> shift) & 511];
        if (is_block(*slot))
            block_split(s, slot, va);
        if (!*slot) {
            uintptr_t page = create ? fresh_page() : 0;
            if (!page)
                return NULL;
            // Peers in EL0 may walk here at once. Show them the zeroes first.
            sync_stores();
            *slot = page | TABLE;
        }
        if (create)
            *slot |= table_part((va >> (shift - 9)) & 511);
        table = direct(*slot & ADDR);
    }
    l->last.span = va >> 21;
    l->last.table = table;
    l->last.parent = slot;
    return &table[index];
}

uint64_t peek(struct space *s, uintptr_t va)
{
    struct layout *l = layout_of(s->root);
    if (l->last.table && l->last.span == va >> 21)
        return l->last.table[va >> 12 & 511];
    uint64_t *slot = va < USER_TOP && s->root ? middle(s, va, false) : NULL;
    if (slot && is_block(*slot))
        return pte_unblock(*slot) + (va & (HUGE_SIZE - PAGE_SIZE));
    if (!slot || !*slot)
        return 0;
    l->last.span = va >> 21;
    l->last.table = direct(*slot & ADDR);
    l->last.parent = slot;
    return l->last.table[va >> 12 & 511];
}

bool user_root(struct space *s)
{
    if (s->root)
        return true;
    uintptr_t pa = alloc_pages(ROOT_PAGES);
    if (!pa)
        return false;
    page_zero(direct(pa));
    struct layout *l = layout_of(pa);
    unsigned part = this_cpu()->id % LISTS;
    *l = (struct layout){.root = pa, .part = part, .prev = &lists[part].first};
    spin_lock(&lists[part].lock, RANK_MAPS);
    if ((l->next = lists[part].first))
        l->next->prev = &l->next;
    lists[part].first = l;
    spin_unlock(&lists[part].lock);
    s->root = pa;
    s->parts = 0;
    return true;
}

// After its regions and tables.
void user_root_free(struct space *s)
{
    struct layout *l = layout_of(s->root);
    struct spin *lock = &lists[l->part].lock;
    spin_lock(lock, RANK_MAPS);
    if ((*l->prev = l->next))
        l->next->prev = l->prev;
    spin_unlock(lock);
    free_pages(s->root, ROOT_PAGES);
}

void *user_page(struct space *s, uintptr_t va, bool write, bool exec)
{
    if (!va || va >= USER_TOP || va % PAGE_SIZE || (write && exec))
        return NULL;
    uint64_t *slot = user_root(s) ? walk(s, va, true) : NULL;
    if (!slot || *slot)
        return NULL;
    uintptr_t page = fresh_page();
    if (!page)
        return NULL;
    *slot = leaf(page, 1 | (write ? 2 : 0) | (exec ? 4 : 0));
    return direct(page);
}

// Fill an empty leaf, consuming a reference to pa on success. Peers in EL0
// may walk here at once, so publish the contents and new tables first. Pages
// of a file (OF_FILE) split off on a private store and can be dropped at any
// time. A shared one stays read-only until HELD_BACK is lifted by a fault.
bool user_map(struct space *s, uintptr_t va, uintptr_t pa, unsigned prot, unsigned how)
{
    uint64_t *slot = walk(s, va, true);
    if (!slot || *slot)
        return false;
    uint64_t e = leaf(pa, prot) | (how & OF_FILE ? FILEPG : 0) | (how & IS_SHARED ? SHARED : 0);
    if (how & HELD_BACK)
        e = pte_seal(e);
    else if ((prot & 2) && !(how & IS_SHARED) && ((how & OF_FILE) || page_refs(pa) > 1))
        e = pte_seal(e) | COW;
    if (prot & 4)
        publish_code();
    sync_stores();
    *slot = e;
    return true;
}

// Fill the empty leaves among n pages that share a leaf table with a page
// mapped before. A frame of 0 is skipped, others get a reference unless how
// says OWNED.
void user_map_near(struct space *s, uintptr_t va, const uintptr_t *frames, unsigned n, unsigned prot, unsigned how)
{
    uint64_t *slot = walk(s, va, true);
    if (slot && n)
        for (uintptr_t p = va; p < va + n * PAGE_SIZE; p += 32 * PAGE_SIZE)
            walk(s, p, true);
    if (slot && n)
        walk(s, va + (n - 1) * PAGE_SIZE, true);
    uint64_t e = leaf(0, prot) | (how & OF_FILE ? FILEPG : 0) | (how & IS_SHARED ? SHARED : 0);
    if (how & HELD_BACK)
        e = pte_seal(e);
    else if ((prot & 2) && !(how & (IS_SHARED | OWNED)))
        e = pte_seal(e) | COW;
    if (!slot)
        return;
    if (prot & 4)
        publish_code();
    sync_stores();
    for (unsigned i = 0; i < n; i++)
        if (frames[i] && !slot[i]) {
            if (!(how & OWNED))
                page_get(frames[i]);
            slot[i] = e | frames[i];
        }
}

// Number of empty leaves from va on, at most n and within one leaf table.
unsigned user_vacant(struct space *s, uintptr_t va, unsigned n)
{
    uint64_t *slot = walk(s, va, true);
    unsigned count = 0, left = 512 - ((va >> 12) & 511);
    while (slot && count < n && count < left && !slot[count])
        count++;
    return count;
}

// What EL0 may do with this page right now, in protection bits.
unsigned user_allows(struct space *s, uintptr_t va)
{
    uint64_t e = peek(s, va);
    if (!e)
        return 0;
    if (!(e & 1))
        return 64;
    return 8 | (e & USER ? 1 | (pte_sealed(e) ? 0 : 2) : 0) | (pte_exec(e) ? 4 : 0) |
           (e & COW ? 16 : 0) | (e & SHARED ? 32 : 0);
}

// The first store to a shared file page. Its owner knows about it by now.
void user_writable(struct space *s, uintptr_t va)
{
    uint64_t *slot = walk(s, va, false);
    cpu_quiesce_range(s->root, va & ~(PAGE_SIZE - 1), (va | (PAGE_SIZE - 1)) + 1);
    *slot = pte_open(*slot & ~GUARD) | AF;
}

// The page was used since the last sweep. Such leaves are in no TLB.
void user_touch(struct space *s, uintptr_t va)
{
    uint64_t *slot = middle(s, va, false);
    *(is_block(*slot) ? slot : walk(s, va, false)) |= AF;
}

// Replace a swap entry.
bool user_unswap(struct space *s, uintptr_t va, uintptr_t pa, unsigned prot)
{
    uint64_t *slot = walk(s, va, false), guard = *slot & GUARD;
    *slot = 0;
    bool ok = user_map(s, va, pa, prot, 0);
    if (guard)
        *slot = pte_seal(*slot) | GUARD | COW;
    return ok;
}

uint64_t user_entry(struct space *s, uintptr_t va)
{
    return peek(s, va);
}

uintptr_t user_frame(struct space *s, uintptr_t va)
{
    return peek(s, va) & ADDR;
}

// TTBR0 is detached throughout EL1. cpu_quiesce stops other CPUs and marks
// cached translations for discarding before any live leaf changes.
int cow_write(struct space *s, uintptr_t va)
{
    struct layout *l = layout_of(s->root);
    bool table = l->last.table && l->last.span == va >> 21;
    uint64_t *slot = table ? NULL : middle(s, va, false);
    if (slot && is_block(*slot) && (*slot & COW) && block_reuse(s, slot, va))
        return 0;
    slot = walk(s, va, false);
    if (!slot || !(*slot & COW))
        return -EFAULT;
    cpu_quiesce_range(s->root, va & ~(PAGE_SIZE - 1), (va | (PAGE_SIZE - 1)) + 1);
    uintptr_t old = *slot & ADDR, pa = old;
    if (page_refs(old) > 1) {
        pa = frame_alloc();
        if (!pa)
            return -ENOMEM;
        if (old == physical(zero_page))
            page_zero(direct(pa));
        else
            page_copy(direct(pa), direct(old));
    }
    *slot = pte_open(*slot & ~(ADDR | COW | FILEPG | GUARD)) | pa | AF | (pte_exec(*slot) ? 0 : HOT);
    if (old != pa) {
        if (pte_exec(*slot)) {
            clean_code(pa);
            publish_code();
        }
        free_pages(old, 1);
    }
    return 0;
}

// EL0 entry detached TTBR0. Filling an empty leaf needs no TLB maintenance.
bool user_mapped(struct space *s, uintptr_t va)
{
    return peek(s, va);
}

// Can the block at from move as it is?
static bool whole(struct space *s, uintptr_t from, uintptr_t to, size_t left)
{
    if ((from | to) % HUGE_SIZE || left < HUGE_SIZE)
        return false;
    uint64_t *slot = middle(s, from, false);
    return slot && is_block(*slot) && user_hollow(s, to);
}

// Move leaves for mremap. All destination tables exist before the first one
// moves, so a lack of memory leaves the source intact.
bool user_move(struct space *s, uintptr_t from, uintptr_t to, size_t len)
{
    for (size_t i = 0; i < len; i += PAGE_SIZE) {
        if (whole(s, from + i, to + i, len - i)) {
            if (!middle(s, to + i, true))
                return false;
            i += HUGE_SIZE - PAGE_SIZE;
            continue;
        }
        uint64_t *slot = walk(s, from + i, false);
        if (slot && *slot && !walk(s, to + i, true))
            return false;
    }
    for (size_t i = 0; i < len; i += PAGE_SIZE) {
        if (whole(s, from + i, to + i, len - i)) {
            uint64_t *block = middle(s, from + i, false);
            *middle(s, to + i, true) = *block;
            *block = 0;
            i += HUGE_SIZE - PAGE_SIZE;
            continue;
        }
        uint64_t *slot = walk(s, from + i, false);
        if (!slot || !*slot)
            continue;
        uint64_t e = *slot;
        *slot = 0;
        *walk(s, to + i, true) = e;
    }
    return true;
}

// Parent and child mostly write to the same few pages right after a fork, the
// stack above all. Copying those at once costs less than a fault on each side.
struct copying { unsigned spare; bool forget, changed; struct space *to; };

// Publish every new table immediately for recursive rollback. A parent
// left write-protected after failure can take the sole-owner fast path.
static bool duplicate(struct copying *c, uintptr_t pa, uintptr_t src, unsigned depth)
{
    uint64_t *to = direct(pa), *from = direct(src & ADDR);
    TABLE_EACH(p, from, src) {
        uint64_t *out = to + (p - from);
        if (depth > 1) {
            if (depth == 3 && p == from + 511 && c->spare)
                c->spare += STACK_HOT; // the rest is used up before the stack comes
            if (is_block(*p)) {
                uintptr_t table = alloc_pages(1);
                if (!table)
                    return false;
                spare_put(c->to, table);
                c->to->blocks++;
                if (!pte_sealed(*p)) {
                    *p = pte_seal(*p) | COW;
                    c->changed = true;
                }
                huge_get(*p & ADDR);
                *out = *p;
                continue;
            }
            uintptr_t table = fresh_page();
            if (!table)
                return false;
            *out = table | (*p & ~ADDR);
            if (!duplicate(c, table, *p, depth - 1))
                return false;
            continue;
        }
        if (!(*p & 1)) { // in swap, where the other bits mean nothing
            swap_dup(*p);
            *out = *p;
            continue;
        }
        if (!pte_sealed(*p) && !(*p & SHARED)) {
            if ((*p & HOT) && !c->forget && c->spare && (pa = alloc_pages(1))) {
                c->spare--;
                page_copy(direct(pa), direct(*p & ADDR));
                *out = (*p & ~ADDR) | pa;
                continue;
            }
            *p = pte_seal(*p & ~HOT) | COW;
            c->changed = true;
        }
        *p & (SHARED | FILEPG) ? page_get(*p & ADDR) : page_share(*p & ADDR);
        *out = *p;
    }
    return true;
}

bool space_copy(struct space *dst, struct space *src)
{
    struct copying c = {.spare = pages_plenty(SPARE_PAGES) ? HOT_PAGES : 0, .to = dst};
    dst->root = 0;
    dst->blocks = 0;
    dst->spares = 0;
    dst->forks = 0;
    dst->dense = 0;
    dst->stack = src->stack;
    dst->snapshot = NULL;
    if ((!cpu_exclusive() && !space_plain()) || !user_root(dst))
        return false;
    space_own(dst, true);
    c.forget = !(++src->forks % 8);
    cpu_stop(src->root);
    dst->parts = src->parts;
    dst->snapshot = src->snapshot;
    if (dst->snapshot)
        __atomic_fetch_add(&dst->snapshot->refs, 1, __ATOMIC_RELAXED);
    bool ok = duplicate(&c, dst->root, src->root | src->parts, 3) && region_copy(dst, src);
    if (c.changed)
        cpu_forget(src->root); // still stopped
    if (ok)
        space_own(dst, false); // whoever starts the child publishes it
    else
        space_free(dst);
    return ok;
}
