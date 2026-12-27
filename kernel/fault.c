// Demand paging. space_fault fills one leaf from its region, fault_resolve
// also sleeps for the disk or for memory. System calls whose user copies hit
// a cold page are replayed by fault_syscall.
#include <kernel/disk.h>
#include <kernel/smp.h>
#include <kernel/cgroup.h>
#include <kernel/swap.h>
#include <kernel/timer.h>
#include <kernel/uffd.h>
#include <kernel/share.h>

#define GUARD (256 * PAGE_SIZE) // kept free below a growing stack
#define BLOCK (8 * PAGE_SIZE)
#define AHEAD 64
#define PLENTY 16384 // free pages from which spare ones are handed out

// Any access below the main stack extends it, up to RLIMIT_STACK below the
// initial stack pointer. Arguments above that do not count.
static struct region *grow(struct space *s, uintptr_t va, struct task *t)
{
    struct region *r = region_after(s->root, va);
    if (!r || r->kind != STACK || !t || va < PAGE_SIZE)
        return NULL;
    va &= ~(PAGE_SIZE - 1);
    uint64_t limit = t->proc->stack_limit;
    if (s->stack - va > limit)
        return NULL;
    uintptr_t gap = va > GUARD ? va - GUARD : 0;
    if (!region_vacant(s->root, gap, r->start))
        return NULL;
    region_grow(r, va);
    return r;
}

// tmpfs and shared memory never sleep.
static int memory_map(struct space *s, struct region *r, uintptr_t va, unsigned need)
{
    struct inode *n = r->file->node;
    size_t pos = r->offset + (va - r->start);
    bool shared = r->flags & R_SHARED;
    uintptr_t pa;
    unsigned how = OF_FILE | (shared ? IS_SHARED : 0);
    // Whoever fills a hole has to find all mappings of it. No sharer does, nor
    // does one take a page away from an inode.
    if (!cpu_exclusive() && !chunk_present(n, pos))
        return FAULT_BLOCKED;
    if (shared && (need & 2)) {
        char *p = frame_spare() ? chunk_fill(n, pos) : NULL;
        if (!p)
            return FAULT_OOM;
        pa = physical(p);
    } else {
        pa = physical(chunk(n, pos));
        // A hole can be filled later, this mapping then has to fault again.
        if (shared && pa == physical(zero_page))
            how |= HELD_BACK;
    }
    if (!shared && (need & 2)) {
        uintptr_t own = frame_alloc();
        if (!own)
            return FAULT_OOM;
        page_copy(direct(own), direct(pa));
        pa = own;
        how = 0;
    } else
        page_get(pa);
    if (r->prot & 4)
        clean_code(pa);
    if (user_map(s, va, pa, r->prot, how))
        return 0;
    free_pages(pa, 1);
    return FAULT_OOM;
}

// Fill the empty leaves of a range of private memory. Stops if memory ends.
static void fill_range(struct space *s, struct region *r, uintptr_t lo, uintptr_t hi)
{
    while (lo < hi) {
        uintptr_t frames[AHEAD];
        unsigned want = (hi - lo) / PAGE_SIZE, n = 0;
        want = user_vacant(s, lo, want < AHEAD ? want : AHEAD);
        while (n < want && (frames[n] = alloc_pages(1)))
            page_zero(direct(frames[n++]));
        user_map_near(s, lo, frames, n, r->prot, OWNED);
        if (cgroup_bounded)
            cgroup_spend(this_cpu()->current, n);
        if (n < want)
            return;
        lo += (n ? n : 1) * PAGE_SIZE; // step over leaves in use
    }
}

// A store next to a page that is in use already continues a run. Fill as much
// again as the run is long, at least the rest of a small block. One fault
// costs far more than a spare page.
static void ahead(struct space *s, struct region *r, uintptr_t va)
{
    if (!pages_plenty(PLENTY) || (cgroup_bounded && cgroup_full(this_cpu()->current, AHEAD)))
        return;
    size_t run = 0;
    for (size_t n = 1; n < AHEAD && va - r->start >= n * PAGE_SIZE && (user_allows(s, va - n * PAGE_SIZE) & 2); n *= 2)
        run = n * 2;
    uintptr_t lo = va + PAGE_SIZE, hi = lo + (run < 8 ? 7 : run) * PAGE_SIZE;
    if (!run) {
        if (!(lo < r->end && (user_allows(s, lo) & 2)))
            return;
        hi = va; // downwards
        lo = va & ~(BLOCK - 1);
        lo = lo < r->start ? r->start : lo;
    }
    uintptr_t edge = (va | (HUGE_SIZE - 1)) + 1; // the next part may become a block
    if (hi > edge && r->end - edge >= HUGE_SIZE)
        hi = edge;
    fill_range(s, r, lo, hi < r->end ? hi : r->end);
}

// Allocators unmap and map blocks of a size over and over. If the last one of
// this size was in use nearly everywhere, fill the new one right away. Leave
// out one of 16 to notice when that changes.
void fault_expect(struct space *s, struct region *r)
{
    size_t pages = (r->end - r->start) / PAGE_SIZE;
    if (pages <= 64 && (s->dense >> (pages - 1) & 1) && ++s->samples % 16 && pages_plenty(PLENTY) && !cgroup_bounded)
        fill_range(s, r, r->start, r->end);
}

// Relocation writes the data of a library page by page. Copy as many pages
// again as are done already.
static int cow_file(struct space *s, struct region *r, uintptr_t va)
{
    int err = cow_write(s, va);
    unsigned run = 0;
    while (!r->uffd && run < 16 && va - r->start > run * PAGE_SIZE && (user_allows(s, va - (run + 1) * PAGE_SIZE) & 2))
        run++;
    for (; !err && run && (va += PAGE_SIZE) < r->end && pages_plenty(PLENTY); run--)
        if ((user_allows(s, va) & 16) && cow_write(s, va))
            break;
    return err;
}

static int anonymous(struct space *s, struct region *r, uintptr_t va, unsigned need)
{
    uintptr_t pa = physical(zero_page);
    if (!r->uffd && huge_fault(s, r, va, need))
        return 0;
    if (need & 2) {
        if (!(pa = frame_alloc()))
            return FAULT_OOM;
        page_zero(direct(pa));
        if (r->prot & 4)
            clean_code(pa);
    }
    if (user_map(s, va, pa, r->prot, 0)) {
        if ((need & 2) && !(r->prot & 4) && !r->uffd)
            ahead(s, r, va);
        return 0;
    }
    if (need & 2)
        free_pages(pa, 1);
    return FAULT_OOM;
}

// need is 1 to read, 2 to write, 4 to execute, and 0 to fill the leaf whatever
// it permits, for a debugger. Without t nothing may sleep. A sharer of the
// kernel lock comes without t and holds the lock of the space. Before anything
// that it may not do it gets an error, and its fault starts over.
// With t, FAULT_BLOCKED means that t waits on a queue and has to try again.
int space_fault(struct space *s, uintptr_t va, unsigned need, struct task *t)
{
    if (!s->root || va >= USER_TOP)
        return FAULT_MAP;
    struct region *r = region_find(s->root, va);
    if (!r && !(r = grow(s, va, t ? t : this_cpu()->current)))
        return FAULT_MAP;
    if (need & 1 ? !(r->prot & 3) : need && !(r->prot & need))
        return FAULT_ACCESS;
    va &= ~(PAGE_SIZE - 1);
    struct inode *n = r->file ? r->file->node : NULL;
    size_t pos = r->offset + (va - r->start);
    unsigned now = user_allows(s, va);
    if (!cpu_exclusive() && (r->uffd || (now & 64)))
        return FAULT_BLOCKED;
    if (r->uffd) {
        int err = uffd_fault(s, r, va, need, now, t);
        if (err)
            return err;
    }
    if (now & 8) {
        // Another thread may have resolved this page before we got the lock.
        if (!need || (now & need)) {
            user_touch(s, va); // or a sweep looks for unused pages
            return 0;
        }
        if (now & 16)
            return n ? cow_file(s, r, va) : cow_write(s, va);
        // The first store to a shared page. A hole needs its own page first.
        if (!(now & 32) || user_frame(s, va) != physical(zero_page)) {
            if (n && n->ext && !ext_writable)
                return FAULT_BUS;
            if (n && n->ext && !cpu_exclusive())
                return FAULT_BLOCKED;
            if (n && n->ext)
                ext_dirty(user_frame(s, va));
            user_writable(s, va);
            return 0;
        }
        if (!cpu_exclusive())
            return FAULT_BLOCKED;
        cpu_quiesce_range(s->root, va, va + PAGE_SIZE);
        user_zap(s, va, va + PAGE_SIZE, false);
    }
    if (now & 64) {
        if (!r->uffd || !(need & 2))
            return swap_in(s, r, va, need, t);
        int err = swap_in(s, r, va, 1, t);
        return err ? err : space_fault(s, va, need, t); // it may be protected
    }
    if (r->flags & R_FIXED) // grown by nobody, so this page is gone
        return FAULT_BUS;
    if (!n)
        return anonymous(s, r, va, need);
    // Another sharer that makes a file longer stores the size after the pages.
    if (pos >= __atomic_load_n(&n->size, __ATOMIC_ACQUIRE))
        return FAULT_BUS;
    return n->ext ? ext_map(s, r, va, need, t) : memory_map(s, r, va, need);
}

// All it touches is under the lock of the space, in the allocator, or only
// changes under the kernel lock, such as what the block cache holds.
enum share fault_shared(struct task *t, struct frame *f)
{
    uint64_t far, esr = frame_syndrome(f, &far);
    unsigned fault = esr & 0x3c, need = esr >> 26 == 0x20 ? 4 : (esr & 0x140) == 0x40 ? 2 : 1;
    struct space *s = &t->proc->mm->space;
    if (fault - 4 > 8 || !s->root || far >= USER_TOP || cgroup_bounded)
        return SHARE_LEAVE;
    space_lock(s);
    int err = space_fault(s, far, need, NULL);
    space_unlock(s);
    return err ? SHARE_LEAVE : SHARE_DONE;
}

// Allocate a hole for a shared store. This parks like a write system call.
static int fill(struct task *t, struct space *s, uintptr_t va)
{
    if (disk_owner) {
        disk_wait(t);
        return FAULT_BLOCKED;
    }
    struct region *r = region_find(s->root, va);
    struct dentry *file = r->file;
    size_t pos = r->offset + ((va & ~(PAGE_SIZE - 1)) - r->start);
    retain(file);
    int err = ext_fill(file->node, pos);
    release(file);
    return err ? err == -ENOMEM ? FAULT_OOM : FAULT_BUS : 0;
}

// For the task whose exception or system call this CPU handles, or for one
// about to receive a signal. 0 means the access can be repeated at once.
int fault_resolve(struct task *t, uintptr_t va, unsigned need)
{
    return fault_remote(t, &t->proc->mm->space, va, need);
}

// The same for a page of another process that t looks into.
int fault_remote(struct task *t, struct space *s, uintptr_t va, unsigned need)
{
    int err = space_fault(s, va, need, t);
    if (err == FAULT_DISK)
        err = t == this_cpu()->current ? fill(t, s, va) : FAULT_BUS;
    return err == FAULT_OOM ? memory_short(t) : err;
}

struct space *space_live(uintptr_t root)
{
    struct task *t = this_cpu()->current;
    if (root && t && t->proc && t->proc->mm->space.root == root)
        return &t->proc->mm->space;
    for (unsigned i = 0; root && i < task_end; i++)
        if (processes[i] && processes[i]->saved && processes[i]->proc->mm->space.root == root)
            return &processes[i]->proc->mm->space;
    return NULL;
}

// A copy inside the current system call failed only for lack of a page. The
// call has undone or not begun its work, so fetch the page and start over.
// Returns false if the address turned out to be bad after all.
int fault_syscall(struct task *t)
{
    uintptr_t va = t->cold;
    t->cold = 0;
    struct space *s = space_live(t->coldroot);
    int err = s ? fault_remote(t, s, va, t->coldneed) : 0;
    return !err || err == FAULT_BLOCKED;
}

// MAP_POPULATE and locked mappings. Errors leave the rest to later faults, as
// on Linux. Large ranges pause so that others get the kernel lock.
void fault_populate(struct task *t)
{
    struct space *s = &t->proc->mm->space;
    for (unsigned n = 0; t->populate.lo < t->populate.hi; n++) {
        uintptr_t va = t->populate.lo;
        struct region *r = region_find(s->root, va);
        if (!r)
            break;
        if (!(r->prot & 7)) {
            t->populate.lo = r->end;
            continue;
        }
        if (n == 1024) {
            t->wake = monotonic_ns();
            deadline_add(t->wake);
            t->state = WAITING;
            return;
        }
        // Do not dirty shared files, only private memory gets its own frames.
        unsigned need = (r->prot & 2) && !(r->flags & R_SHARED) ? 2 : r->prot & 3 ? 1 : 4;
        int err = (user_allows(s, va) & need) ? 0 : fault_resolve(t, va, need);
        if (err == FAULT_BLOCKED)
            return;
        if (err)
            break;
        t->populate.lo = va + PAGE_SIZE;
    }
    t->populate = (struct range){0};
}
