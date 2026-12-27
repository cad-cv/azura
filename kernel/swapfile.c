// swapon and swapoff for a disk, a partition or an ext4 file with the header
// mkswap writes, and /proc/swaps. kernel/swap.c moves the pages.
#include <kernel/sysno.h>
#include <kernel/swap.h>
#include <kernel/driver.h>
#include <kernel/smp.h>
#include "cache.h"

struct header { // of page 0, after 1024 spare bytes
    uint32_t version, last_page, bad_pages;
    unsigned char uuid[16], volume[16];
    uint32_t padding[117], bad[1];
};
#define MAX_BAD 637
#define HEADER 1024
#define MAGIC 4086

static void forget(struct swap_area *a)
{
    for (unsigned i = 0; i < a->counts_pages; i++)
        free_pages(physical(a->counts) + i * PAGE_SIZE, 1);
    kfree(a->runs);
    if (a->file) {
        a->file->node->swap = false;
        if (a->file->node->device == VDA)
            cache_drop(); // what it holds is older than the disk
        release(a->file);
    }
    *a = (struct swap_area){0};
    swap_active = false;
    for (unsigned i = 0; i < SWAP_AREAS; i++)
        swap_active |= swap_areas[i].file != NULL;
}

// The blocks of a file never move while it is in use, so look them up once.
static int extents(struct swap_area *a, struct inode *n, unsigned pages)
{
    unsigned room = 0;
    for (unsigned at = 0; at < pages;) {
        struct extent e;
        if (ext_find(n, at, &e, NULL, true))
            return -EIO;
        if (!e.block) // a hole or a preallocated extent
            return -EINVAL;
        unsigned run = e.run < pages - at ? e.run : pages - at;
        struct swap_run *last = a->nruns ? &a->runs[a->nruns - 1] : NULL;
        if (last && last->block + last->count == e.block) {
            last->count += run;
            at += run;
            continue;
        }
        if (a->nruns == room) {
            struct swap_run *more = kmalloc((room = room ? room * 2 : 16) * sizeof *more);
            if (!more)
                return -ENOMEM;
            memcpy(more, a->runs, a->nruns * sizeof *more);
            kfree(a->runs);
            a->runs = more;
        }
        a->runs[a->nruns++] = (struct swap_run){at, run, e.block};
        at += run;
    }
    return 0;
}

static int linear(struct swap_area *a, size_t block, unsigned pages)
{
    if (!(a->runs = kmalloc(sizeof *a->runs)))
        return -ENOMEM;
    a->runs[a->nruns++] = (struct swap_run){0, pages, block};
    return 0;
}

static struct { bool done, ok; } header_read;
static void got_header(void *arg, bool ok)
{
    (void)arg;
    header_read.done = true;
    header_read.ok = ok;
    cache_wake();
}

// Read the first page. This parks like any other metadata access.
static int read_header(struct swap_area *a, void *page)
{
    if (!a->dev)
        return block_copy(a->runs[0].block, 0, page, PAGE_SIZE, 0);
    header_read.done = false;
    a->dev->swap(a->dev, READ_BLOCK, a->runs[0].block * PAGE_SIZE, &page, 1, got_header, NULL);
    while (!header_read.done)
        cache_wait(NULL);
    return header_read.ok ? 0 : -EIO;
}

static int parse(struct swap_area *a, unsigned pages, char *page)
{
    struct header *h = (struct header *)(page + HEADER);
    int err = read_header(a, page);
    if (err)
        return err;
    if (memcmp(page + MAGIC, "SWAPSPACE2", 10) || h->version != 1 || !h->last_page || h->last_page >= pages ||
        h->bad_pages > MAX_BAD)
        return -EINVAL;
    a->pages = h->last_page + 1;
    unsigned frames = (a->pages * 2UL + PAGE_SIZE - 1) / PAGE_SIZE;
    uintptr_t pa = alloc_frames(frames, 1);
    if (!pa)
        return -ENOMEM;
    a->counts = direct(pa);
    a->counts_pages = frames;
    memset(a->counts, 0, frames * PAGE_SIZE);
    a->counts[0] = SWAP_BAD;
    a->next = 1;
    for (unsigned i = 0; i < h->bad_pages; i++)
        if (h->bad[i] && h->bad[i] < a->pages && !a->counts[h->bad[i]]) {
            a->counts[h->bad[i]] = SWAP_BAD;
            a->used++;
        }
    return 0;
}

static int locate(struct swap_area *a, struct dentry *d, unsigned *pages)
{
    struct inode *n = d->node;
    *pages = n->size / PAGE_SIZE;
    if (n->device == VDA) {
        if (disk_mounted())
            return -EBUSY;
        int err = cache_sync(NULL);
        return err ? err : linear(a, 0, *pages);
    }
    if (n->device == CDEV && cdev_of(n)->swap) {
        a->dev = cdev_of(n);
        *pages = a->dev->size(a->dev) / PAGE_SIZE;
        return linear(a, 0, *pages);
    }
    if (TYPE(d) != REG || !n->ext)
        return -EINVAL;
    if (n->writers || region_text(n, true))
        return -ETXTBSY;
    int err = disk_writeout(n, 0, n->size);
    return err ? err : extents(a, n, *pages);
}

static long turn_on(struct dentry *d, unsigned flags)
{
    static int lowest;
    struct swap_area *a = swap_areas;
    for (struct swap_area *i = swap_areas; i < swap_areas + SWAP_AREAS; i++)
        if (i->file && i->file->node == d->node)
            return -EBUSY;
    while (a < swap_areas + SWAP_AREAS && a->file)
        a++;
    if (a == swap_areas + SWAP_AREAS)
        return -EPERM;
    uintptr_t page = alloc_pages(1);
    if (!page)
        return -ENOMEM;
    unsigned pages = 0;
    struct swap_area fresh = {0};
    int err = locate(&fresh, d, &pages);
    if (!err)
        err = pages < 2 ? -EINVAL : parse(&fresh, pages, direct(page));
    free_pages(page, 1);
    if (err) {
        forget(&fresh);
        return err;
    }
    fresh.prio = flags & 0x8000 ? (int)(flags & 0x7fff) : --lowest;
    fresh.file = d;
    retain(d);
    d->node->swap = true;
    *a = fresh;
    swap_active = true;
    return 0;
}

static struct swap_area *area(struct dentry *d)
{
    for (struct swap_area *a = swap_areas; a < swap_areas + SWAP_AREAS; a++)
        if (a->file && a->file->node == d->node)
            return a;
    return NULL;
}

// Bring every page back. Replayed whenever one has to be read.
static long turn_off(struct task *t, struct swap_area *a)
{
    unsigned index = a - swap_areas;
    if (a->leaving != t->tid) {
        if (a->leaving && proc_task(a->leaving))
            return -EBUSY;
        if (a->used > free_page_count() + cache_resident() + swap_free() - (a->pages - 1 - a->used))
            return -ENOMEM;
        a->leaving = t->tid;
        a->scan_task = a->scan_va = 0;
    }
    for (; a->scan_task < task_end; a->scan_task++, a->scan_va = 0) {
        struct task *p = processes[a->scan_task];
        if (!p || p != p->proc->head || !p->proc->refs || !p->proc->mm)
            continue;
        struct space *s = &p->proc->mm->space;
        for (uintptr_t va; (va = user_swapped(s->root, a->scan_va, USER_TOP, index));) {
            a->scan_va = va;
            int err = fault_remote(t, s, va, 0);
            if (err == FAULT_BLOCKED)
                return REPLAY;
            if (err) {
                a->leaving = 0;
                return err == FAULT_BUS ? -EIO : -ENOMEM;
            }
        }
    }
    swap_drop(a);
    if (swap_busy(a)) {
        cache_wait(t);
        return REPLAY;
    }
    for (unsigned i = 1; i < a->pages; i++)
        if (a->counts[i] && a->counts[i] != SWAP_BAD) { // a fork moved some behind the scan
            a->scan_task = a->scan_va = 0;
            t->wake = monotonic_ns();
            t->state = WAITING;
            return REPLAY;
        }
    forget(a);
    return 0;
}

long swap_call(struct task *t, uint64_t *a)
{
    static char path[PATHLEN];
    struct dentry *d;
    if (!capable(t, CAP_SYS_ADMIN))
        return -EPERM;
    int err = user_path(t, a[0], path);
    if (!err)
        err = lookup(t, CWD, path, true, &d);
    if (err)
        return err;
    if (a[8] == SYS_swapon)
        return a[1] & ~0x7ffffUL ? -EINVAL : turn_on(d, a[1]);
    struct swap_area *on = area(d);
    return on ? turn_off(t, on) : -EINVAL;
}

bool swap_device(void)
{
    for (unsigned i = 0; i < SWAP_AREAS; i++)
        if (swap_areas[i].file && swap_areas[i].file->node->device == VDA)
            return true;
    return false;
}

void swap_proc(void)
{
    static char path[PATHLEN];
    emit("Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n");
    for (struct swap_area *a = swap_areas; a < swap_areas + SWAP_AREAS; a++) {
        if (!a->file)
            continue;
        struct task *t = this_cpu()->current;
        const char *name = path_of(t, a->file, path) >= 0 ? path : a->file->name;
        emit("%s\t\t\t\t%s\t%l\t\t%l\t\t%s%u\n", name, TYPE(a->file) == REG ? "file\t" : "partition",
             (a->pages - 1) * 4UL, a->used * 4UL, a->prio < 0 ? "-" : "", (unsigned)(a->prio < 0 ? -a->prio : a->prio));
    }
}
