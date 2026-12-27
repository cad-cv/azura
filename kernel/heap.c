// kmalloc splits page-backed spans into 16-byte-aligned blocks and finds room
// through free lists by size class. Every CPU keeps some small blocks of each
// size for itself, the rest is under one spin lock.
#include <kernel/mm.h>
#include <kernel/boot.h>
#include <kernel/share.h>
#include <kernel/smp.h>
#include <kernel/spin.h>

struct block {
    struct block *prev, *next;
    size_t size;
    unsigned char used; // IN_BIN: free, but only for one CPU
};

struct span {
    struct span *next, *prev;
    size_t pages, pad;
};

// Free blocks carry their list links in the payload. Class c holds sizes
// from 16 << c up to twice that, so any block of a higher class fits.
struct link {
    struct block *prev, *next;
};
#define SMALL 1024 // largest size with bins
#define FULL 32
enum { FREE, USED, IN_BIN };
static struct bins {
    struct block *head[SMALL / 16]; // linked by next of struct link
    unsigned char count[SMALL / 16];
} __attribute__((aligned(128))) bins[MAX_CPUS];
static struct spin lock; // all that follows
#define CLASSES 31
static struct block *lists[CLASSES];
static struct span *spans;
#define OVERHEAD (sizeof(struct span) + sizeof(struct block))
_Static_assert(OVERHEAD % 16 == 0 && sizeof(struct block) % 16 == 0 &&
               sizeof(struct link) == 16, "alignment");
_Static_assert((RAM_LIMIT - RAM_BASE) >> 4 <= 1UL << (CLASSES - 1), "classes");

static struct link *link_of(struct block *b)
{
    return (struct link *)(b + 1);
}

static struct block **list(size_t size)
{
    return &lists[59 - __builtin_clzl(size)];
}

static void put(struct block *b)
{
    struct block **l = list(b->size);
    b->used = FREE;
    *link_of(b) = (struct link){NULL, *l};
    if (*l)
        link_of(*l)->prev = b;
    *l = b;
}

static void drop(struct block *b)
{
    struct link *k = link_of(b);
    if (k->prev)
        link_of(k->prev)->next = k->next;
    else
        *list(b->size) = k->next;
    if (k->next)
        link_of(k->next)->prev = k->prev;
}

static void *take(struct block *b, size_t size)
{
    drop(b);
    if (b->size - size >= sizeof(*b) + 16) {
        struct block *rest = (void *)((char *)(b + 1) + size);
        *rest = (struct block){ b, b->next, b->size - size - sizeof(*b), FREE };
        if (rest->next)
            rest->next->prev = rest;
        b->next = rest;
        b->size = size;
        put(rest);
    }
    b->used = USED;
    return b + 1;
}

static struct block *fit(size_t size)
{
    struct block **own = list(size), *b = *own;
    for (unsigned i = 0; b && i < 8; i++, b = link_of(b)->next)
        if (b->size >= size)
            return b;
    for (struct block **l = own + 1; l < lists + CLASSES; l++)
        if (*l)
            return *l;
    // Finish the same class before growing the heap.
    for (; b; b = link_of(b)->next)
        if (b->size >= size)
            return b;
    return NULL;
}

static void *allocate(size_t size)
{
    struct block *b = fit(size);
    if (b)
        return take(b, size);

    size_t pages = (size + OVERHEAD + PAGE_SIZE - 1) / PAGE_SIZE;
    // Room may come out of the block cache, which frees nothing on the heap.
    uintptr_t pa = alloc_pages(pages);
    if (!pa)
        return NULL;
    struct span *s = direct(pa);
    *s = (struct span){ spans, NULL, pages, 0 };
    if (spans)
        spans->prev = s;
    spans = s;
    b = (void *)(s + 1);
    *b = (struct block){ .size = pages * PAGE_SIZE - OVERHEAD };
    put(b);
    return take(b, size);
}

// Sharers get NULL when memory runs short and leave the call to the holder of
// the kernel lock.
void *kmalloc(size_t size)
{
    if (!size || size > (RAM_END < RAM_LIMIT ? RAM_END : RAM_LIMIT) - RAM_BASE - OVERHEAD)
        return NULL;
    size = (size + 15) & ~15UL;
    if (size <= SMALL) {
        struct bins *own = &bins[this_cpu()->id];
        unsigned class = size / 16 - 1;
        struct block *b = own->head[class];
        if (b) {
            own->head[class] = link_of(b)->next;
            own->count[class]--;
            b->used = USED;
            return b + 1;
        }
    }
    spin_lock(&lock, RANK_HEAP);
    void *p = allocate(size);
    spin_unlock(&lock);
    return p;
}

static void merge_next(struct block *b)
{
    struct block *n = b->next;
    b->size += sizeof(*n) + n->size;
    b->next = n->next;
    if (b->next)
        b->next->prev = b;
}

static void release(struct block *b)
{
    if (b->next && b->next->used == FREE) {
        drop(b->next);
        merge_next(b);
    }
    if (b->prev && b->prev->used == FREE) {
        b = b->prev;
        drop(b);
        merge_next(b);
    }
    if (b->prev || b->next) {
        put(b);
        return;
    }

    struct span *s = (struct span *)b - 1;
    if (s->prev ? s->prev->next != s : spans != s)
        panic("invalid heap span");
    if (s->next)
        s->next->prev = s->prev;
    if (s->prev)
        s->prev->next = s->next;
    else
        spans = s->next;
    if (!free_pages(physical(s), s->pages))
        panic("invalid heap pages");
}

void kfree(void *ptr)
{
    if (!ptr)
        return;
    struct block *b = (struct block *)ptr - 1;
    if (b->used != USED)
        panic("heap block freed twice");
    if (b->size <= SMALL) {
        struct bins *own = &bins[this_cpu()->id];
        unsigned class = b->size / 16 - 1;
        if (own->count[class] < FULL) {
            b->used = IN_BIN;
            link_of(b)->next = own->head[class];
            own->head[class] = b;
            own->count[class]++;
            return;
        }
    }
    spin_lock(&lock, RANK_HEAP);
    release(b);
    spin_unlock(&lock);
}

// Empty the bins of all CPUs, for the holder of the kernel lock.
void heap_flush(void)
{
    if (lock.held)
        return; // looking for memory for the heap itself
    retire_flush();
    spin_lock(&lock, RANK_HEAP);
    for (unsigned i = 0; i < cpu_count; i++)
        for (unsigned class = 0; class < SMALL / 16; class++) {
            for (struct block *b = bins[i].head[class], *next; b; b = next) {
                next = link_of(b)->next;
                release(b);
            }
            bins[i].head[class] = NULL;
            bins[i].count[class] = 0;
        }
    spin_unlock(&lock);
}

#ifdef CONFIG_KTEST
size_t heap_usage(void)
{
    heap_flush();
    size_t bytes = 0;
    for (struct span *s = spans; s; s = s->next)
        for (struct block *b = (void *)(s + 1); b; b = b->next)
            if (b->used)
                bytes += b->size;
    return bytes;
}

size_t heap_objects(void)
{
    heap_flush();
    size_t objects = 0;
    for (struct span *s = spans; s; s = s->next)
        for (struct block *b = (void *)(s + 1); b; b = b->next)
            objects += b->used;
    return objects;
}

size_t heap_pages(void)
{
    heap_flush();
    size_t pages = 0;
    for (struct span *s = spans; s; s = s->next)
        pages += s->pages;
    return pages;
}
#endif
