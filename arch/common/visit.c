// Walks over the filled leaves of a range: user_protect, user_zap,
// user_resident, and for swap user_sweep and user_swapped.
#include <kernel/vfs.h>
#include <kernel/driver.h>
#include <kernel/smp.h>
#include <kernel/swap.h>
#include <kernel/uffd.h>
#include "tables.h"

uint64_t leaf(uintptr_t pa, unsigned prot)
{
    return pte_leaf(pa, prot, fb_uncached && pa - fb_base < FB_SIZE);
}

// Visit the filled leaves of a range. Whole absent tables cost one step, and so
// do parts of a leaf table that were never used.
typedef bool visitor(uint64_t *slot, uintptr_t va, void *arg); // true ends the visit
// Handles the given pages of a block, false to get its leaves one by one.
typedef bool block_visitor(struct space *, uint64_t *slot, uintptr_t va, unsigned pages, void *arg);
static void visit(struct space *s, uintptr_t va, uintptr_t end, visitor *f, block_visitor *g, void *arg)
{
    while (s->root && va < end) {
        uint64_t *table = direct(s->root);
        unsigned shift = 30, parts = 0;
        while (shift > 12 && table[(va >> shift) & 511]) {
            uint64_t *slot = &table[(va >> shift) & 511];
            if (is_block(*slot)) {
                uintptr_t next = (va | (HUGE_SIZE - 1)) + 1;
                if (g(s, slot, va, ((next < end ? next : end) - va) / PAGE_SIZE, arg))
                    break;
                block_split(s, slot, va);
            }
            uint64_t e = table[(va >> shift) & 511];
            parts = table_parts(e);
            table = direct(e & ADDR);
            shift -= 9;
        }
        if (shift > 12) {
            va = (va | ((1UL << shift) - 1)) + 1;
            continue;
        }
        for (unsigned i = (va >> 12) & 511; i < 512 && va < end;) {
            if (!(parts >> i / 32 & 1)) {
                va += (32 - i % 32) * PAGE_SIZE;
                i += 32 - i % 32;
                continue;
            }
            if (table[i] && f(&table[i], va, arg))
                return;
            i++, va += PAGE_SIZE;
        }
    }
}

// Shared file pages keep waiting for their first store in RO.
static bool reprotect(uint64_t *slot, uintptr_t va, void *arg)
{
    (void)va;
    if (!(*slot & 1))
        return false; // the region tells what it permits once it is back
    unsigned prot = *(unsigned *)arg;
    uintptr_t pa = *slot & ADDR;
    uint64_t keep = *slot & (SHARED | FILEPG);
    bool seal = *slot & GUARD;
    if (prot & 4)
        clean_code(pa);
    if (keep & SHARED)
        seal |= !!(keep & FILEPG);
    else if ((prot & 2) && ((keep & FILEPG) || (*slot & GUARD) || page_refs(pa) > 1)) {
        keep |= COW;
        seal = true;
    }
    keep |= *slot & GUARD;
    uint64_t e = leaf(pa, prot);
    *slot = (seal ? pte_seal(e) : e) | keep;
    return false;
}

static bool reprotect_block(struct space *s, uint64_t *slot, uintptr_t va, unsigned pages, void *arg)
{
    (void)s, (void)va;
    unsigned prot = *(unsigned *)arg;
    if (pages < 512 || (prot & 4) || (*slot & GUARD))
        return false;
    uintptr_t pa = *slot & ADDR;
    uint64_t e = pte_block(leaf(pa, prot));
    *slot = (prot & 2) && !huge_sole(pa) ? pte_seal(e) | COW : e;
    return true;
}

// The caller stopped the other CPUs.
void user_protect(struct space *s, uintptr_t start, uintptr_t end, unsigned prot)
{
    visit(s, start, end, reprotect, reprotect_block, &prot);
    if (prot & 4)
        publish_code();
}

struct zap { bool file; unsigned count; };
static bool zap(uint64_t *slot, uintptr_t va, void *arg)
{
    (void)va;
    struct zap *z = arg;
    if (z->file && !(*slot & FILEPG))
        return false;
    uint64_t e = *slot;
    uintptr_t pa = e & ADDR;
    *slot = 0;
    if (!(e & 1)) {
        swap_put(e);
        return false;
    }
    free_pages(pa, 1);
    z->count += pa != physical(zero_page);
    return false;
}

static bool zap_block(struct space *s, uint64_t *slot, uintptr_t va, unsigned pages, void *arg)
{
    (void)va;
    struct zap *z = arg;
    if (z->file)
        return true;
    if (pages < 512)
        return false;
    uintptr_t pa = *slot & ADDR;
    *slot = 0;
    huge_put(pa);
    block_drop(s);
    z->count += 512;
    return true;
}

// Empty leaves again, all or only those that alias a file. Their tables
// stay until the range is unmapped. The caller stopped the other CPUs.
unsigned user_zap(struct space *s, uintptr_t start, uintptr_t end, bool file)
{
    struct zap z = {file, 0};
    visit(s, start, end, zap, zap_block, &z);
    return z.count;
}

static bool count(uint64_t *slot, uintptr_t va, void *arg)
{
    (void)va;
    struct resident *r = arg;
    if (!(*slot & 1)) {
        r->swap++;
        return false;
    }
    uintptr_t pa = *slot & ADDR;
    if (pa == physical(zero_page))
        return false;
    bool file = *slot & (FILEPG | SHARED);
    // The file itself holds one reference to its pages.
    unsigned maps = page_refs(pa) - file;
    r->total++;
    r->file += file;
    r->pss += PAGE_SIZE / (maps ? maps : 1);
    r->kinds[maps > 1][file ? !pte_sealed(*slot) : 1]++;
    return false;
}

static bool count_block(struct space *s, uint64_t *slot, uintptr_t va, unsigned pages, void *arg)
{
    (void)s;
    struct resident *r = arg;
    r->huge += pages == 512 ? 512 : 0;
    for (unsigned i = 0; i < pages; i++) {
        unsigned maps = page_refs((*slot & ADDR) + (va & (HUGE_SIZE - 1)) + i * PAGE_SIZE);
        r->total++;
        r->pss += PAGE_SIZE / maps;
        r->kinds[maps > 1][1]++;
    }
    return true;
}

struct resident user_resident(uintptr_t root, uintptr_t start, uintptr_t end)
{
    struct resident r = {0};
    struct space s = {.root = root};
    visit(&s, start, end, count, count_block, &r);
    return r;
}

// Take private pages nobody used since the last sweep, all with force. The
// caller stopped the CPUs of this space, which flush before they go on.
struct state { struct sweep *w; uintptr_t next; };
static bool sweep(uint64_t *slot, uintptr_t va, void *arg)
{
    struct state *st = arg;
    struct sweep *w = st->w;
    uint64_t e = *slot;
    if (!w->budget || w->full)
        return true;
    w->budget--;
    st->next = va + PAGE_SIZE;
    if (!(e & 1) || (e & (FILEPG | SHARED)) || !page_plain(e & ADDR) || (w->sole && page_refs(e & ADDR) > 1))
        return false;
    if ((e & AF) && !w->force) {
        *slot = e & ~AF;
        return false;
    }
    uint64_t entry = swap_evict(e & ADDR);
    if (!entry) {
        w->full = true;
        st->next = va;
        return true;
    }
    *slot = entry | (e & GUARD);
    page_put(e & ADDR);
    w->taken++;
    return false;
}

static bool sweep_block(struct space *s, uint64_t *slot, uintptr_t va, unsigned pages, void *arg)
{
    (void)s;
    struct state *st = arg;
    struct sweep *w = st->w;
    if (!w->budget || w->full || (w->sole && !huge_sole(*slot & ADDR)))
        return true;
    if (!(*slot & AF) || w->force)
        return false; // its pages go one by one
    *slot &= ~AF;
    w->budget--;
    st->next = va + pages * PAGE_SIZE;
    return true;
}

void user_sweep(struct sweep *w, uintptr_t *va, uintptr_t end)
{
    struct state st = {w, *va};
    visit(w->s, *va, end, sweep, sweep_block, &st);
    *va = w->budget && !w->full ? end : st.next;
}

struct search { unsigned area; uintptr_t found; };
static bool swapped(uint64_t *slot, uintptr_t va, void *arg)
{
    struct search *f = arg;
    if (!(*slot & 1) && (*slot >> 8 & 7) == f->area)
        f->found = va;
    return f->found;
}

static bool no_block(struct space *s, uint64_t *slot, uintptr_t va, unsigned pages, void *arg)
{
    (void)s, (void)slot, (void)va, (void)pages, (void)arg;
    return true;
}

uintptr_t user_swapped(uintptr_t root, uintptr_t va, uintptr_t end, unsigned area)
{
    struct search f = {area, 0};
    struct space s = {.root = root};
    visit(&s, va, end, swapped, no_block, &f);
    return f.found;
}

// userfaultfd write protection. Private pages become copy-on-write, so that
// lifting it leaves the rest to the ordinary fault.
static bool guard(uint64_t *slot, uintptr_t va, void *arg)
{
    (void)va;
    if (!*(bool *)arg)
        *slot &= ~GUARD;
    else if (*slot & 1)
        *slot = pte_seal(*slot) | GUARD | (*slot & SHARED ? 0 : COW);
    else
        *slot |= GUARD;
    return false;
}

static bool guard_block(struct space *s, uint64_t *slot, uintptr_t va, unsigned pages, void *arg)
{
    (void)s;
    return pages == 512 && !guard(slot, va, arg);
}

// The caller stopped the other CPUs.
void user_guard(struct space *s, uintptr_t va, uintptr_t end, bool on)
{
    visit(s, va, end, guard, guard_block, &on);
}

bool user_guarded(struct space *s, uintptr_t va)
{
    return peek(s, va) & GUARD;
}
