// Contiguous physical page allocator, for holders and sharers of the kernel
// lock. Every CPU has a box of free frames, everything else is under one spin
// lock. page_cached marks block cache frames, whose pins cache_pinned then
// follows. page_setup finds room for the tables, five bytes per page, and
// get_ready fills them in when a group of pages is first used.
#include "stash.h"
#include <kernel/disk.h>
#include <kernel/mm.h>
#include <kernel/boot.h>
#include <kernel/summary.h>
#include <kernel/smp.h>
#include <kernel/spin.h>

#define NPAGES ((RAM_END - RAM_BASE) / PAGE_SIZE)
enum state { FREE, HEAD, TAIL, CACHED, BOXED }; // CACHED is a HEAD the block cache owns, BOXED is free in a box
#define GROUP 256UL // pages that share a count, two groups make a block
#define READY 0x8000 // in the count: the group's states and references are valid
#define GROUPS(pages) (((pages) / 512 + 1) * 2)
#define TABLES(pages) \
    (GROUPS(pages) * (GROUP * 5 + 2) + 8 * (SUMMARY_WORDS(GROUPS(pages)) + SUMMARY_WORDS(GROUPS(pages) / 2)))
static uint64_t fixed[TABLES((RAM_LIMIT - RAM_BASE) / PAGE_SIZE) / 8 + 1];
static uint32_t *refs;
static uint16_t *busy;
static unsigned char *state;
static struct summary open, empty; // groups with a free page, blocks with nothing else
static size_t hint, allocated; // the latter counts what is in boxes
static struct spin lock;       // the tables above, but not refs and state of frames that have an owner
// Free frames that only their CPU takes, the last one freed first. The holder
// of the kernel lock may empty all of them.
#define BOX 512
#define PORTION 64 // moved at a time
#define RUNS 8     // of each length
static struct box {
    unsigned count; // of single frames
    struct { unsigned count; uint32_t first[RUNS]; } run[2];
    uint32_t frame[BOX];
} __attribute__((aligned(128))) boxes[MAX_CPUS];
// Every process needs a run of each of these: top table and stack.
static const unsigned lengths[2] = {ROOT_PAGES, TASK_PAGES};
extern char kernel_end[];
_Alignas(PAGE_SIZE) char zero_page[PAGE_SIZE];

static size_t first_page(void)
{
    return (physical(kernel_end) - RAM_BASE) / PAGE_SIZE;
}

size_t page_tables(size_t pages)
{
    return TABLES(pages);
}

void page_setup(uintptr_t tables)
{
    size_t groups = GROUPS(NPAGES), blocks = groups / 2;
    uint64_t *p = tables ? direct(tables) : fixed;
    size_t zeroed = SUMMARY_WORDS(groups) + SUMMARY_WORDS(blocks);
    memset(p, 0, zeroed * 8);
    summary_init(&open, p, groups);
    summary_init(&empty, p + SUMMARY_WORDS(groups), blocks);
    refs = (uint32_t *)(p + zeroed);
    busy = (uint16_t *)(refs + groups * GROUP);
    state = (unsigned char *)(busy + groups);
    memset(busy, 0, groups * 2);
    for (size_t g = first_page() / GROUP; g * GROUP < NPAGES; g++)
        summary_set(&open, g);
    for (size_t b = (first_page() + 511) / 512; b < NPAGES / 512; b++)
        summary_set(&empty, b);
    hint = first_page();
}

static void get_ready(size_t group)
{
    if (busy[group] & READY)
        return;
    memset(&state[group * GROUP], FREE, GROUP);
    memset(&refs[group * GROUP], 0, GROUP * sizeof *refs);
    // state_at looks without the lock, READY goes last.
    __atomic_store_n(&busy[group], busy[group] | READY, __ATOMIC_RELEASE);
}

// For pages that need not have an owner.
static enum state state_at(size_t i)
{
    return __atomic_load_n(&busy[i / GROUP], __ATOMIC_ACQUIRE) & READY ? state[i] : FREE;
}

// Count a page of a group that is ready.
static void taken(size_t i)
{
    unsigned n = busy[i / GROUP]++;
    if (n == READY)
        summary_clear(&empty, i / 512);
    if (n == READY + GROUP - 1)
        summary_clear(&open, i / GROUP);
    allocated++;
}

static void given(size_t i)
{
    size_t g = i / GROUP;
    unsigned n = --busy[g];
    if (n == READY + GROUP - 1)
        summary_set(&open, g);
    if (n == READY && !(busy[g ^ 1] & ~READY) && g / 2 * 512 >= first_page() && (g / 2 + 1) * 512 <= NPAGES)
        summary_set(&empty, g / 2);
    allocated--;
}

// Taken forever, like the inside of a run that nobody owns.
void page_hole(uintptr_t from, uintptr_t to)
{
    if (from < physical(kernel_end))
        from = physical(kernel_end);
    for (size_t i = (from - RAM_BASE) / PAGE_SIZE; i < (to - RAM_BASE + PAGE_SIZE - 1) / PAGE_SIZE; i++) {
        get_ready(i / GROUP);
        if (state[i] != FREE)
            continue;
        state[i] = TAIL;
        refs[i] = 1;
        taken(i);
    }
}

static uintptr_t claim(size_t start, size_t count, bool split)
{
    for (size_t i = start; i < start + count; i++) {
        state[i] = split || i == start ? HEAD : TAIL;
        refs[i] = 1;
        taken(i);
    }
    return RAM_BASE + start * PAGE_SIZE;
}

// Under the lock.
static uintptr_t search(size_t count, size_t alignment, bool split)
{
    size_t run = 0, next = hint;
    for (size_t g = hint / GROUP; (g = summary_next(&open, g)) != SUMMARY_NONE; g++) {
        size_t i = g * GROUP > hint ? g * GROUP : hint, end = (g + 1) * GROUP;
        if (i != next)
            run = 0; // groups without a free page in between
        next = end = end < NPAGES ? end : NPAGES;
        get_ready(g);
        for (; i < end; i++) {
            if (state[i] != FREE || (!run && i % alignment)) {
                run = 0;
                continue;
            }
            if (++run < count)
                continue;
            size_t start = i + 1 - count;
            if (count == 1 || start == hint)
                hint = i + 1;
            return claim(start, count, split);
        }
    }
    return 0;
}

// Back to the common pool, under the lock.
static void unbox(struct box *b, unsigned keep)
{
    unsigned n = b->count;
    while (n > keep) {
        size_t i = b->frame[--n];
        state[i] = FREE;
        given(i);
        if (i < hint)
            hint = i;
    }
    __atomic_store_n(&b->count, n, __ATOMIC_RELAXED);
}

static void given_run(size_t start, size_t count)
{
    for (size_t i = start; i < start + count; i++) {
        refs[i] = 0;
        state[i] = FREE;
        given(i);
    }
    if (start < hint)
        hint = start;
}

static void unbox_all(void)
{
    for (unsigned i = 0; i < cpu_count; i++) {
        unbox(&boxes[i], 0);
        for (unsigned k = 0; k < 2; k++)
            while (boxes[i].run[k].count)
                given_run(boxes[i].run[k].first[--boxes[i].run[k].count], lengths[k]);
    }
}

// Sharers get 0 when memory runs short and leave the call to the holder of the
// kernel lock, who may take frames from the block cache and out of the boxes.
static uintptr_t allocate(size_t count, size_t alignment, bool split)
{
    if (!count || count > NPAGES - first_page())
        return 0;
    for (bool emptied = false;;) {
        spin_lock(&lock, RANK_PAGES);
        uintptr_t pa = search(count, alignment, split);
        spin_unlock(&lock);
        if (pa || !cpu_exclusive())
            return pa;
        if (emptied && !cache_reclaim())
            return 0;
        stash_empty();
        heap_flush(); // whatever these gave went to a box
        spin_lock(&lock, RANK_PAGES);
        unbox_all();
        spin_unlock(&lock);
        emptied = true;
    }
}

// The oldest entries are the coldest, so they go first.
static void box_put(size_t i)
{
    struct box *b = &boxes[this_cpu()->id];
    if (b->count == BOX) {
        spin_lock(&lock, RANK_PAGES);
        for (unsigned n = 0; n < PORTION; n++) {
            size_t old = b->frame[n];
            state[old] = FREE;
            given(old);
            if (old < hint)
                hint = old;
        }
        spin_unlock(&lock);
        memmove(b->frame, b->frame + PORTION, (BOX - PORTION) * sizeof *b->frame);
        __atomic_store_n(&b->count, BOX - PORTION, __ATOMIC_RELAXED);
    }
    refs[i] = 0;
    state[i] = BOXED;
    b->frame[b->count] = i;
    __atomic_store_n(&b->count, b->count + 1, __ATOMIC_RELAXED);
}

static bool box_fill(struct box *b)
{
    spin_lock(&lock, RANK_PAGES);
    unsigned n = 0;
    for (uintptr_t pa; n < PORTION && (pa = search(1, 1, false)); n++) {
        size_t i = (pa - RAM_BASE) / PAGE_SIZE;
        refs[i] = 0;
        state[i] = BOXED;
        b->frame[PORTION - 1 - n] = i; // the lowest is used first
    }
    spin_unlock(&lock);
    if (n < PORTION)
        memmove(b->frame, b->frame + PORTION - n, n * sizeof *b->frame);
    __atomic_store_n(&b->count, n, __ATOMIC_RELAXED);
    return n;
}

uintptr_t alloc_pages(size_t count)
{
    struct box *b = &boxes[this_cpu()->id];
    if (count != 1) {
        for (unsigned k = 0; k < 2; k++)
            if (count == lengths[k] && b->run[k].count) {
                size_t start = b->run[k].first[b->run[k].count - 1];
                __atomic_store_n(&b->run[k].count, b->run[k].count - 1, __ATOMIC_RELAXED);
                for (size_t i = start; i < start + count; i++) {
                    state[i] = i == start ? HEAD : TAIL;
                    refs[i] = 1;
                }
                return RAM_BASE + start * PAGE_SIZE;
            }
        return allocate(count, 1, false);
    }
    if (!b->count && !box_fill(b))
        return allocate(1, 1, false);
    size_t i = b->frame[b->count - 1];
    __atomic_store_n(&b->count, b->count - 1, __ATOMIC_RELAXED);
    state[i] = HEAD;
    refs[i] = 1;
    return RAM_BASE + i * PAGE_SIZE;
}

// Contiguous, individually referenceable frames for device mappings.
uintptr_t alloc_frames(size_t count, size_t alignment)
{
    return allocate(count, alignment, true);
}

// Drop one reference. True if it was the last one. The acquire half pairs with
// the release half of the other owners: all their stores to the frame come
// before its next use.
static inline bool drop(size_t i)
{
    // Only owners add references, so a single one cannot change behind our back.
    if (__atomic_load_n(&refs[i], __ATOMIC_ACQUIRE) <= 1)
        return true;
    uint32_t left = cpu_alone() ? --refs[i] : __atomic_sub_fetch(&refs[i], 1, __ATOMIC_ACQ_REL);
    if (left == 1 && __atomic_load_n(&state[i], __ATOMIC_RELAXED) == CACHED)
        cache_pinned(RAM_BASE + i * PAGE_SIZE, false);
    return !left;
}

bool free_pages(uintptr_t pa, size_t count)
{
    if (pa < physical(kernel_end) || pa >= RAM_END || pa % PAGE_SIZE || !count)
        return false;
    size_t start = (pa - RAM_BASE) / PAGE_SIZE;
    if (count > NPAGES - start)
        return false;
    if (state_at(start) == FREE || state[start] == BOXED) {
        print("page double free at ");
        hex(pa);
        print("\n");
        return false;
    }
    if (state[start] != HEAD && state[start] != CACHED)
        return false;
    size_t end = start + count;
    for (size_t i = start + 1; i < end; i++)
        if (state_at(i) != TAIL)
            return false;
    if (end < NPAGES && state_at(end) == TAIL)
        return false;
    if (count == 1) {
        if (drop(start))
            box_put(start);
        return true;
    }
    struct box *b = &boxes[this_cpu()->id]; // a run has one owner
    for (unsigned k = 0; k < 2; k++)
        if (count == lengths[k] && b->run[k].count < RUNS) {
            for (size_t i = start; i < end; i++) {
                refs[i] = 0;
                state[i] = BOXED;
            }
            b->run[k].first[b->run[k].count] = start;
            __atomic_store_n(&b->run[k].count, b->run[k].count + 1, __ATOMIC_RELAXED);
            return true;
        }
    spin_lock(&lock, RANK_PAGES);
    given_run(start, count);
    spin_unlock(&lock);
    return true;
}

// Frames of the kernel image, such as zero_page, and of devices behind the RAM
// are not counted. They pass as always shared.
static bool counted(uintptr_t pa)
{
    return pa >= physical(kernel_end) && pa < RAM_END;
}

// free_pages for a frame that was mapped, so there is less to check.
static inline void put(size_t i)
{
    if (drop(i)) {
        if (state[i] == HEAD)
            box_put(i);
        else
            free_pages(RAM_BASE + i * PAGE_SIZE, 1);
    }
}

void frame_put(size_t i)
{
    put(i);
}

// Keep the reference for the next page_get on this CPU. The frame has an owner
// besides the stash, the cache, or had one when its first spare came here.
static __attribute__((noinline)) bool stashed(size_t i)
{
    struct stash *s = stashes[this_cpu()->id];
    struct spare *e = s ? &s->of[i % STASH] : NULL;
    if (!e)
        return false;
    if (e->count && e->frame == i) {
        if (e->count == SPARES)
            return false;
        e->count++;
        return true;
    }
    if (__atomic_load_n(&state[i], __ATOMIC_RELAXED) != CACHED || cache_mapped(RAM_BASE + i * PAGE_SIZE))
        return false;
    size_t old = e->frame, count = e->count;
    *e = (struct spare){i, 1};
    s->used = true;
    while (count--)
        frame_put(old);
    return true;
}

void page_put(uintptr_t pa)
{
    size_t i = (pa - RAM_BASE) / PAGE_SIZE;
    if (counted(pa) && (cpu_alone() || !stashed(i)))
        put(i);
}

size_t free_page_count(void)
{
#ifdef CONFIG_KTEST // what is in the bins of the heap is no leak
    if (cpu_exclusive())
        heap_flush();
#endif
    size_t free = NPAGES - first_page() - __atomic_load_n(&allocated, __ATOMIC_RELAXED);
    for (unsigned i = 0; i < cpu_count; i++)
        free += __atomic_load_n(&boxes[i].count, __ATOMIC_RELAXED) +
                __atomic_load_n(&boxes[i].run[0].count, __ATOMIC_RELAXED) * ROOT_PAGES +
                __atomic_load_n(&boxes[i].run[1].count, __ATOMIC_RELAXED) * TASK_PAGES;
    return free;
}

// Without a look at the boxes of all CPUs, whose counts change all the time.
bool pages_plenty(size_t count)
{
    return NPAGES - first_page() - __atomic_load_n(&allocated, __ATOMIC_RELAXED) >= count || free_page_count() >= count;
}

// Only live single-page allocations may acquire additional references.
void page_get(uintptr_t pa)
{
    if (!counted(pa))
        return;
    size_t i = (pa - RAM_BASE) / PAGE_SIZE;
    if (!cpu_alone()) {
        struct stash *s = stashes[this_cpu()->id];
        struct spare *e = s ? &s->of[i % STASH] : NULL;
        if (e && e->count && e->frame == i) {
            e->count--;
            return;
        }
    }
    uint32_t before = cpu_alone() ? refs[i]++ : __atomic_fetch_add(&refs[i], 1, __ATOMIC_RELAXED);
    if (before == 1 && state[i] == CACHED)
        cache_pinned(pa, true);
}

// The same for a frame that only the caller could hand out: private memory under
// the lock of its space. A count of one is the caller's and nobody else looks at
// it, so a store is enough. Others see it after the lock was passed on.
void page_share(uintptr_t pa)
{
    uint32_t *n = counted(pa) ? &refs[(pa - RAM_BASE) / PAGE_SIZE] : NULL;
    if (n && __atomic_load_n(n, __ATOMIC_RELAXED) == 1)
        __atomic_store_n(n, 2, __ATOMIC_RELAXED);
    else
        page_get(pa);
}

// The block cache owns one reference to each of its frames. Any other one
// pins the frame. Unmark a frame before dropping the cache's reference.
void page_cached(uintptr_t pa, bool cached)
{
    state[(pa - RAM_BASE) / PAGE_SIZE] = cached ? CACHED : HEAD;
}

// Exact for the holder of the kernel lock. To sharers a frame of the cache may
// seem to have more owners than it has, see stash.h.
unsigned page_refs(uintptr_t pa)
{
    if (!counted(pa))
        return 2;
    size_t i = (pa - RAM_BASE) / PAGE_SIZE;
    unsigned n = __atomic_load_n(&refs[i], __ATOMIC_ACQUIRE);
    if (n > 1 && cpu_count > 1 && state[i] == CACHED && cpu_exclusive()) {
        stash_settle(i);
        n = refs[i];
    }
    return n;
}

// Neither part of the kernel image nor of the block cache.
bool page_plain(uintptr_t pa)
{
    return counted(pa) && state_at((pa - RAM_BASE) / PAGE_SIZE) == HEAD;
}

// Blocks come from the top of memory and single pages from the bottom, which
// keeps whole blocks free for long.
uintptr_t huge_alloc(void)
{
    spin_lock(&lock, RANK_PAGES);
    size_t b = summary_prev(&empty, SUMMARY_NONE), i = b * 512;
    if (b == SUMMARY_NONE) {
        spin_unlock(&lock);
        return 0;
    }
    memset(&state[i], HEAD, 512);
    for (size_t j = i; j < i + 512; j++)
        refs[j] = 1;
    for (size_t g = 2 * b; g < 2 * b + 2; g++) {
        __atomic_store_n(&busy[g], READY | GROUP, __ATOMIC_RELEASE);
        summary_clear(&open, g);
    }
    summary_clear(&empty, b);
    allocated += 512;
    spin_unlock(&lock);
    return RAM_BASE + i * PAGE_SIZE;
}

#define ONES 0x0000000100000001UL // two counts at once
static uint64_t *pairs(uintptr_t pa)
{
    return (uint64_t *)&refs[(pa - RAM_BASE) / PAGE_SIZE];
}

void huge_get(uintptr_t pa)
{
    uint64_t *p = pairs(pa);
    if (cpu_alone())
        for (unsigned i = 0; i < 256; i++)
            p[i] += ONES;
    else // atomic operations are far slower, see page_share
        for (unsigned i = 0; i < 256; i++)
            if (__atomic_load_n(&p[i], __ATOMIC_RELAXED) == ONES)
                __atomic_store_n(&p[i], 2 * ONES, __ATOMIC_RELAXED);
            else
                __atomic_fetch_add(&p[i], ONES, __ATOMIC_RELAXED);
}

bool huge_sole(uintptr_t pa)
{
    uint64_t *p = pairs(pa), other = 0;
    for (unsigned i = 0; i < 256; i++)
        other |= p[i] ^ ONES;
    __atomic_thread_fence(__ATOMIC_ACQUIRE); // see drop
    return !other;
}

void huge_put(uintptr_t pa)
{
    size_t i = (pa - RAM_BASE) / PAGE_SIZE;
    if (!huge_sole(pa)) {
        // Two at once like huge_get. No half can borrow from the other, since the
        // caller owns a reference to each. These frames are never in the cache.
        uint64_t *p = pairs(pa);
        bool alone = cpu_alone();
        for (size_t at = i; at < i + 512; at += 2, p++) {
            uint64_t before = alone ? *p : __atomic_fetch_sub(p, ONES, __ATOMIC_ACQ_REL);
            if (alone)
                *p = before - ONES;
            if ((uint32_t)before == 1)
                put(at); // the count is zero already, see drop
            if (before >> 32 == 1)
                put(at + 1);
        }
        return;
    }
    spin_lock(&lock, RANK_PAGES);
    memset(&refs[i], 0, 512 * sizeof *refs);
    memset(&state[i], FREE, 512);
    for (size_t g = i / GROUP; g < i / GROUP + 2; g++) {
        busy[g] = READY;
        summary_set(&open, g);
    }
    summary_set(&empty, i / 512);
    allocated -= 512;
    if (i < hint)
        hint = i;
    spin_unlock(&lock);
}
