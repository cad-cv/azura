// Moves private pages to swap and back. A page whose I/O or other mappings are
// not done yet stays in held[], where both directions find it.
#include <kernel/swap.h>
#include <kernel/driver.h>
#include <kernel/boot.h>
#include <kernel/smp.h>
#include "cache.h"

#define HELD 8192
#define HASH 4096
#define FRESH_NS 100000000 // a page just read waits that long for its reader
#define LOW 1024     // free pages below which the tick starts to swap
#define ENOUGH 2048  // free pages it aims for
#define SCAN 8192    // leaves looked at by one call
#define AROUND 8     // slots read by one fault

struct swap_area swap_areas[SWAP_AREAS];
bool swap_active;
struct swap_stats swap_stats;
static struct held {
    struct held *next, *peer; // chains by entry and by frame
    uint64_t entry;
    uintptr_t pa; // holds a reference, 0 in a free one
    unsigned char io;
    bool failed; // could not be read
    uint64_t until; // keep it for the task that asked
    bool stuck;  // could not be written, memory has the only copy
} held[HELD], *by_entry[HASH], *by_frame[HASH], *spare;
static unsigned top;
static struct batch {
    struct held *v[SWAP_RUN];
    unsigned count;
    bool active;
} batches[DISK_SLOTS], *open;
static unsigned flying; // pages being written

static struct swap_area *area_of(uint64_t e) { return &swap_areas[e >> 8 & 7]; }
static unsigned slot_of(uint64_t e) { return (e & SWAP_ENTRY) >> 12; }

static struct held **chain(uint64_t e) { return &by_entry[(e >> 12 ^ e >> 8) % HASH]; }
static struct held **frame_chain(uintptr_t pa) { return &by_frame[pa / PAGE_SIZE % HASH]; }

static struct held *find(uint64_t e)
{
    struct held *h = *chain(e);
    while (h && h->entry != e)
        h = h->next;
    return h;
}

static struct held *find_frame(uintptr_t pa)
{
    struct held *h = *frame_chain(pa);
    while (h && h->pa != pa)
        h = h->peer;
    return h;
}

static void slot_free(uint64_t e)
{
    area_of(e)->used--;
}

// Drops the page. Its slot goes too unless leaves still name it.
static void drop(struct held *h)
{
    struct held **p = chain(h->entry);
    while (*p != h)
        p = &(*p)->next;
    *p = h->next;
    p = frame_chain(h->pa);
    while (*p != h)
        p = &(*p)->peer;
    *p = h->peer;
    if (!area_of(h->entry)->counts[slot_of(h->entry)])
        slot_free(h->entry);
    page_put(h->pa);
    *h = (struct held){.next = spare};
    spare = h;
}

// Drop what nobody maps and the disk has. With all also pages that still have
// other leaves, those get a slot of their own later. Returns how many wait for
// their reader.
static unsigned settle(bool all)
{
    uint64_t now = monotonic_ns();
    unsigned fresh = 0;
    for (struct held *h = held; h < held + top; h++)
        if (h->pa && !h->io && !h->failed && !h->stuck && (all || page_refs(h->pa) == 1)) {
            if (h->until > now && page_refs(h->pa) == 1)
                fresh++;
            else
                drop(h);
        }
    return fresh;
}

static struct held *hold(uint64_t e, uintptr_t pa)
{
    if (!spare && top == HELD)
        settle(true);
    struct held *h = spare;
    if (h)
        spare = h->next;
    else if (top < HELD)
        h = &held[top++];
    else
        return NULL;
    *h = (struct held){.next = *chain(e), .peer = *frame_chain(pa), .entry = e, .pa = pa};
    *chain(e) = *frame_chain(pa) = h;
    return h;
}

void swap_put(uint64_t e)
{
    e &= SWAP_ENTRY;
    struct swap_area *a = area_of(e);
    if (--a->counts[slot_of(e)])
        return;
    struct held *h = find(e);
    if (!h)
        slot_free(e);
    else if (!h->io)
        drop(h);
}

void swap_dup(uint64_t e)
{
    area_of(e)->counts[slot_of(e)]++;
}

static void finish(struct held *h, bool write, bool ok)
{
    h->io = 0;
    h->stuck = write && !ok;
    h->failed = !write && !ok;
    h->until = write ? 0 : monotonic_ns() + FRESH_NS;
    if (!area_of(h->entry)->counts[slot_of(h->entry)] || (write && ok && page_refs(h->pa) == 1))
        drop(h);
}

static void done(void *arg, bool ok)
{
    struct batch *b = arg;
    bool write = b->v[0]->io == WRITING;
    if (write)
        flying -= b->count;
    for (unsigned i = 0; i < b->count; i++)
        finish(b->v[i], write, ok);
    b->active = false;
    b->count = 0;
    cache_wake();
}

// Where a slot lives and how many follow it there.
static size_t place(struct swap_area *a, unsigned slot, unsigned *run)
{
    struct swap_run *r = &a->runs[a->last];
    if (slot < r->slot || slot >= r->slot + r->count) {
        unsigned lo = 0, hi = a->nruns;
        while (hi - lo > 1) {
            unsigned mid = (lo + hi) / 2;
            if (a->runs[mid].slot <= slot)
                lo = mid;
            else
                hi = mid;
        }
        a->last = lo;
        r = &a->runs[lo];
    }
    *run = r->count - (slot - r->slot);
    return r->block + (slot - r->slot);
}

static bool device_full(struct swap_area *a, unsigned keep)
{
    unsigned active = 0;
    for (unsigned i = 0; i < DISK_SLOTS; i++)
        active += batches[i].active;
    return active + keep >= DISK_SLOTS || (!a->dev && disk_stats.inflight + keep >= disk_slots);
}

static struct batch *batch_new(void)
{
    struct batch *b = batches;
    while (b->active)
        b++;
    b->active = true;
    b->count = 0;
    return b;
}

static void submit(struct batch *b, enum operation op)
{
    void *pages[SWAP_RUN];
    uint64_t e = b->v[0]->entry;
    struct swap_area *a = area_of(e);
    unsigned run;
    size_t block = place(a, slot_of(e), &run);
    for (unsigned i = 0; i < b->count; i++) {
        pages[i] = direct(b->v[i]->pa);
        b->v[i]->io = op == READ_BLOCK ? READING : WRITING;
    }
    if (op == WRITE_BLOCK)
        flying += b->count;
    if (a->dev)
        a->dev->swap(a->dev, op, block * PAGE_SIZE, pages, b->count, done, b);
    else {
        cache_bypass(op, block, pages, b->count, done, b);
        disk_kick();
    }
}

void swap_flush(void)
{
    if (!open)
        return;
    struct batch *b = open;
    open = NULL;
    if (b->count)
        submit(b, WRITE_BLOCK);
    else
        b->active = false;
}

static bool usable(struct swap_area *a)
{
    return a->file && a->used < a->pages - 1 && !(a->leaving && proc_task(a->leaving));
}

// The next free slot of the area with the highest priority, or 0.
static uint64_t slot_new(void)
{
    struct swap_area *best = NULL;
    for (struct swap_area *a = swap_areas; a < swap_areas + SWAP_AREAS; a++)
        if (usable(a) && (!best || a->prio > best->prio))
            best = a;
    if (!best)
        return 0;
    for (unsigned n = 0; n < best->pages; n++) {
        unsigned slot = best->next;
        best->next = slot + 1 < best->pages ? slot + 1 : 1;
        uint64_t e = (uint64_t)slot << 12 | (uint64_t)(best - swap_areas) << 8 | SWAPPED;
        if (!best->counts[slot] && !find(e)) // a freed one may still be written
            return e;
    }
    return 0;
}

uint64_t swap_evict(uintptr_t pa)
{
    struct held *h = page_refs(pa) > 1 ? find_frame(pa) : NULL;
    if (h) {
        if (h->io == READING)
            return 0;
        area_of(h->entry)->counts[slot_of(h->entry)]++;
        return h->entry;
    }
    struct swap_area *a;
    uint64_t e = slot_new();
    if (!e)
        return 0;
    a = area_of(e);
    if (open && open->count) {
        unsigned run;
        uint64_t last = open->v[open->count - 1]->entry;
        place(a, slot_of(last), &run);
        if (open->count == SWAP_RUN || e != last + PAGE_SIZE || run < 2)
            swap_flush();
    }
    if (!open) {
        if (device_full(a, 2)) {
            a->next = slot_of(e);
            return 0;
        }
        open = batch_new();
    }
    if (!(h = hold(e, pa))) {
        a->next = slot_of(e);
        return 0;
    }
    page_get(pa);
    a->used++;
    a->counts[slot_of(e)] = 1;
    h->io = WRITING; // from now on, the caller submits
    open->v[open->count++] = h;
    swap_stats.out++;
    return e;
}

// One step of the clock. fruitless counts laps without a single victim, after
// the first one the pages in use go as well.
static struct { unsigned task, laps; uintptr_t va; } hand;

bool swap_out(bool force)
{
    struct sweep w = {.budget = SCAN};
    unsigned visited = 0;
    if (!swap_active)
        return false;
    settle(false);
    while (w.budget && !w.full && w.taken + flying < ENOUGH && visited <= task_end) {
        struct task *t = processes[hand.task];
        bool usable = t && t == t->proc->head && t->proc->refs && t->proc->mm;
        struct space *s = usable ? &t->proc->mm->space : NULL;
        struct region *r = usable ? region_after(s->root, hand.va) : NULL;
        if (!r) {
            visited++;
            hand.va = 0;
            if (++hand.task >= task_end) {
                hand.task = 0;
                hand.laps++;
            }
            continue;
        }
        if (hand.va < r->start)
            hand.va = r->start;
        if ((r->flags & (R_SHARED | R_FIXED | R_LOCKED))) {
            hand.va = r->end;
            continue;
        }
        cpu_quiesce(s->root);
        w.s = s;
        w.sole = r->flags & R_KIN;
        w.force = force && hand.laps;
        user_sweep(&w, &hand.va, r->end);
    }
    swap_flush();
    if (w.taken)
        hand.laps = 0;
    return w.taken || flying;
}

// MADV_PAGEOUT. False if t waits for free request slots, the call starts over.
bool swap_range(struct task *t, struct space *s, uintptr_t lo, uintptr_t hi)
{
    struct sweep w = {.s = s, .budget = -1u, .force = true};
    if (!swap_active || !swap_free())
        return true;
    settle(false);
    cpu_quiesce(s->root);
    user_sweep(&w, &lo, hi);
    swap_flush();
    if (!w.full || !flying)
        return true;
    cache_wait(t);
    return false;
}

// For a task that found no memory. False once nothing is left to swap.
bool swap_wait(struct task *t)
{
    if (!swap_active)
        return false;
    bool freed = swap_out(true);
    if (flying) {
        cache_wait(t);
        return true;
    }
    unsigned fresh = settle(false);
    if (!freed && !fresh && (hand.laps >= 3 || !swap_free())) {
        hand.laps = 0;
        return false;
    }
    if (t) { // look at the rest after others had a turn
        t->wake = monotonic_ns() + (fresh ? 5000000 : 0);
        t->state = WAITING;
    }
    return true;
}

// fork copies tables at once and cannot wait halfway. False if t waits.
bool swap_ready(struct task *t)
{
    if (!swap_active || free_page_count() >= ENOUGH)
        return true;
    uintptr_t root = t->proc->mm->space.root;
    size_t need = 128;
    for (struct region *r = *regions_of(root); r; r = r->next)
        if (r->root == root)
            need += (r->end - r->start) / (512 * PAGE_SIZE) + 1;
    if (need > LOW + LOW / 2)
        need = LOW + LOW / 2;
    return free_page_count() >= need || !swap_wait(t);
}

// Keeps some memory free, so that few faults have to wait.
void swap_tick(void)
{
    if (!swap_active || free_page_count() >= LOW)
        return;
    while (free_page_count() < ENOUGH)
        if (!cache_reclaim()) {
            if (free_page_count() + flying < ENOUGH)
                swap_out(false);
            return;
        }
}

// Bring in one page and the ones that went out with it.
static int fetch(uint64_t e, struct task *t)
{
    struct swap_area *a = area_of(e);
    unsigned run, slot = slot_of(e);
    if (device_full(a, 0))
        return cache_wait(t);
    place(a, slot, &run);
    struct batch *b = batch_new();
    while (b->count < run && b->count < AROUND && slot + b->count < a->pages) {
        uint64_t next = e + b->count * PAGE_SIZE;
        if (b->count && (!a->counts[slot + b->count] || a->counts[slot + b->count] == SWAP_BAD || find(next) ||
                         free_page_count() < LOW))
            break;
        uintptr_t pa = b->count ? alloc_pages(1) : frame_alloc();
        struct held *h = pa ? hold(next, pa) : NULL;
        if (!h) {
            if (pa)
                page_put(pa);
            break;
        }
        h->io = READING; // or the next hold may drop it to make room
        b->v[b->count++] = h;
        swap_stats.in++;
    }
    if (!b->count) {
        b->active = false;
        return FAULT_OOM;
    }
    submit(b, READ_BLOCK);
    cache_wait(t);
    return FAULT_BLOCKED;
}

// Start a read and park until something completes, for kernel/prefault.c.
void swap_load(struct space *s, uintptr_t va)
{
    uint64_t e = user_entry(s, va) & SWAP_ENTRY;
    if (find(e))
        cache_wait(NULL);
    else if (fetch(e, NULL) == FAULT_OOM)
        swap_wait(NULL);
}

int swap_in(struct space *s, struct region *r, uintptr_t va, unsigned need, struct task *t)
{
    uint64_t leaf = user_entry(s, va), e = leaf & SWAP_ENTRY;
    struct held *h = find(e);
    if (!h)
        return t ? fetch(e, t) : FAULT_BLOCKED;
    if (h->io == READING) {
        if (t)
            cache_wait(t);
        return FAULT_BLOCKED;
    }
    if (h->failed) {
        drop(h); // the next access tries again
        return FAULT_BUS;
    }
    uintptr_t pa = h->pa;
    page_get(pa);
    swap_put(e); // drops h with the last entry
    if (r->prot & 4)
        clean_code(pa);
    user_unswap(s, va, pa, r->prot); // the table is there
    return (need & 2) && (user_allows(s, va) & 16) ? cow_write(s, va) : 0;
}

bool swap_busy(struct swap_area *a)
{
    for (struct held *h = held; h < held + top; h++)
        if (h->pa && h->io && area_of(h->entry) == a)
            return true;
    return false;
}

void swap_drop(struct swap_area *a)
{
    for (struct held *h = held; h < held + top; h++)
        if (h->pa && !h->io && area_of(h->entry) == a)
            drop(h);
}

size_t swap_total(void)
{
    size_t n = 0;
    for (unsigned i = 0; i < SWAP_AREAS; i++)
        n += swap_areas[i].file ? swap_areas[i].pages - 1 : 0;
    return n;
}

size_t swap_free(void)
{
    size_t n = 0;
    for (unsigned i = 0; i < SWAP_AREAS; i++)
        n += swap_areas[i].file ? swap_areas[i].pages - 1 - swap_areas[i].used : 0;
    return n;
}
