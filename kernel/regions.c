// Sorted address ranges of each space, see struct layout. A region owns
// protection and backing, page tables only cache what faults have filled in.
#include <kernel/ipc.h>
#include <kernel/ref.h>
#include <kernel/share.h>
#include <kernel/smp.h>
#include <kernel/uffd.h>

// Lists of the regions that map an inode, for sharers of the kernel lock. All
// processes map the same few libraries, so a CPU adds to a list that it shares
// with few others. The holder of the kernel lock reads all of them.
static struct { struct spin lock; } __attribute__((aligned(64))) maps[MAP_PARTS][32];
static struct spin *maps_lock(struct inode *n, unsigned part)
{
    return &maps[part][(uintptr_t)n / 64 % 32].lock;
}

// Compilers keep hundreds of regions and edit one area again and again.
static struct region *first(uintptr_t root, uintptr_t va)
{
    struct layout *l = layout_of(root);
    return l->near && l->near->start <= va ? l->near : l->regions;
}

static void hold(struct region *r)
{
    retain(r->file);
    if (r->name)
        ref_get(&r->name->refs);
    if (r->file) {
        struct inode *n = r->file->node;
        struct region **list = &n->mapped[r->part = this_cpu()->id % MAP_PARTS];
        ref_get(&n->maps);
        spin_lock(maps_lock(n, r->part), RANK_MAPS);
        if ((r->peer = *list))
            r->peer->peer_prev = &r->peer;
        *list = r;
        r->peer_prev = list;
        spin_unlock(maps_lock(n, r->part));
    }
}

// Regions a sharer removed that were the last to use a file, a name or a shared
// memory segment. The next holder of the kernel lock does the rest.
static struct region *left_over[MAX_CPUS];

static void discard_late(void *list)
{
    struct region *r = *(struct region **)list;
    *(struct region **)list = NULL;
    for (struct region *next; r; r = next) {
        next = r->next;
        if (r->file && !r->file->node->maps && r->file->node->sb->kind == SHMFS)
            shm_detached(r->file->node);
        release(r->file);
        area_name_put(r->name);
        kfree(r);
    }
}

static void discard(struct region *r)
{
    struct layout *l = layout_of(r->root);
    bool last = false;
    if (l->recent == r)
        l->recent = NULL;
    if (l->near == r)
        l->near = NULL;
    if (r->file) {
        struct inode *n = r->file->node;
        spin_lock(maps_lock(n, r->part), RANK_MAPS);
        if ((*r->peer_prev = r->peer))
            r->peer->peer_prev = r->peer_prev;
        spin_unlock(maps_lock(n, r->part));
        last = !(cpu_alone() ? --n->maps : __atomic_sub_fetch(&n->maps, 1, __ATOMIC_ACQ_REL)) && n->sb->kind == SHMFS;
    }
    if (cpu_exclusive()) {
        if (last)
            shm_detached(r->file->node);
        release(r->file);
        area_name_put(r->name);
        kfree(r);
        return;
    }
    // ref_drop leaves the last reference in place, so what is noted stays.
    if (r->file && !last && !ref_drop(&r->file->refs))
        r->file = NULL;
    if (r->name && !ref_drop(&r->name->refs))
        r->name = NULL;
    if (!r->file && !r->name) {
#ifdef CONFIG_KTEST
        memset(r, 0x6b, sizeof *r); // whoever still walks here faults at once
#endif
        kfree(r);
        return;
    }
    struct region **list = &left_over[this_cpu()->id];
    if (!(r->next = *list))
        share_later(discard_late, list);
    *list = r;
}

struct region *region_find(uintptr_t root, uintptr_t va)
{
    struct layout *l = layout_of(root);
    if (l->recent && va >= l->recent->start && va < l->recent->end)
        return l->recent;
    for (struct region *r = first(root, va); r && r->start <= va; r = r->next)
        if (va < r->end)
            return l->recent = r;
    return NULL;
}

// First region that ends after va, whether or not it contains it.
struct region *region_after(uintptr_t root, uintptr_t va)
{
    struct region *last = NULL, *r = first(root, va);
    for (; r; r = r->next)
        if (r->root == root) {
            if (va < r->end)
                break;
            last = r;
        }
    if (last)
        layout_of(root)->near = last;
    return r;
}

bool region_vacant(uintptr_t root, uintptr_t start, uintptr_t end)
{
    struct region *r = region_after(root, start);
    return !r || r->start >= end;
}

static bool joins(struct region *a, struct region *b)
{
    return a->root == b->root && a->end == b->start && a->kind == b->kind && a->prot == b->prot &&
           a->flags == b->flags && a->file == b->file && a->uffd == b->uffd && a->name == b->name && a->kind != STACK &&
           (!a->file || a->offset + (a->end - a->start) == b->offset);
}

// Absorb the successor of the same address space if the two are alike.
static void join_next(struct region *r)
{
    for (struct region **p = &r->next; *p && (*p)->start <= r->end; p = &(*p)->next)
        if (joins(r, *p)) {
            struct region *next = *p;
            r->end = next->end;
            *p = next->next;
            discard(next);
            return;
        }
}

// Takes over r and its file reference. Allocators map thousands of adjacent
// ranges and every edit walks this list, so join them.
static void insert(struct region *r)
{
    struct region **p = regions_of(r->root), *left = NULL;
    struct region *near = layout_of(r->root)->near;
    if (near && near->start < r->start) {
        left = joins(near, r) ? near : NULL;
        p = &near->next;
    }
    for (; *p && (*p)->start < r->start; p = &(*p)->next)
        if (joins(*p, r))
            left = *p;
    if (left) {
        left->end = r->end;
        discard(r);
        r = left;
    } else {
        r->next = *p;
        *p = r;
    }
    join_next(r);
}

// Make at a boundary. Joining the halves again is always harmless.
static bool split(struct space *s, uintptr_t at)
{
    struct region *r = region_find(s->root, at);
    if (!r || r->start == at)
        return true;
    struct region *right = kmalloc(sizeof *right);
    if (!right)
        return false;
    *right = *r;
    hold(right);
    right->offset += at - r->start;
    right->start = r->end = at;
    struct region **p = &r->next;
    while (*p && (*p)->start < at)
        p = &(*p)->next;
    right->next = *p;
    *p = right;
    return true;
}

// Extend a stack downwards. Lists hold several address spaces in order, so
// its place among them can change.
void region_grow(struct region *r, uintptr_t start)
{
    struct region **p = regions_of(r->root);
    layout_of(r->root)->near = NULL;
    while (*p != r)
        p = &(*p)->next;
    *p = r->next;
    r->start = start;
    insert(r);
}

bool region_unmap(struct space *s, uintptr_t lo, uintptr_t hi)
{
    if (hi <= lo || !s->root || region_vacant(s->root, lo, hi))
        return true;
    if (!split(s, lo) || !split(s, hi))
        return false;
    struct region *r = region_after(s->root, lo);
    bool plain = !r->file && !(r->flags & R_SHARED) && (r->prot & 2);
    size_t pages = (hi - lo) / PAGE_SIZE, used = user_remove(s, lo, hi);
    if (plain && pages <= 64) // see fault_expect
        s->dense = used * 4 >= pages * 3 ? s->dense | 1UL << (pages - 1) : s->dense & ~(1UL << (pages - 1));
    struct region *near = layout_of(s->root)->near, **p = near && near->end <= lo ? &near->next : regions_of(s->root);
    while (*p && (*p)->start < hi) {
        r = *p;
        if (r->root != s->root || r->end <= lo)
            p = &r->next;
        else {
            *p = r->next;
            discard(r);
        }
    }
    return true;
}

// Replace whatever is mapped there. Nothing is populated.
bool region_map(struct space *s, const struct region *want)
{
    struct region *r = kmalloc(sizeof *r);
    if (!r)
        return false;
    if (!user_root(s) || !region_unmap(s, want->start, want->end)) {
        kfree(r);
        return false;
    }
    *r = *want;
    r->root = s->root;
    hold(r);
    insert(r);
    return true;
}

// Map device memory or frames that their owner may give up while they are
// mapped. Every leaf exists from the start and holds a reference of its own.
// want needs R_SHARED and R_FIXED. On failure nothing stays mapped.
bool region_fill(struct space *s, const struct region *want, page_source *page)
{
    if (!region_map(s, want))
        return false;
    for (uintptr_t va = want->start; va < want->end; va += PAGE_SIZE) {
        uintptr_t pa = page(want->offset + (va - want->start));
        page_get(pa);
        if (!user_map(s, va, pa, want->prot, IS_SHARED)) {
            free_pages(pa, 1);
            region_unmap(s, want->start, want->end);
            return false;
        }
    }
    return true;
}

// Every page of the range must be mapped, or nothing changes.
bool region_covers(struct space *s, uintptr_t lo, uintptr_t hi)
{
    while (lo < hi) {
        struct region *r = region_find(s->root, lo);
        if (!r)
            return false;
        lo = r->end;
    }
    return true;
}

int region_protect(struct space *s, uintptr_t lo, uintptr_t hi, unsigned prot)
{
    if (!region_covers(s, lo, hi))
        return -ENOMEM;
    for (uintptr_t va = lo; va < hi;) {
        struct region *r = region_find(s->root, va);
        if ((prot & 2) && (r->flags & R_RDONLY))
            return -EACCES;
        va = r->end;
    }
    if (!split(s, lo) || !split(s, hi))
        return -ENOMEM;
    cpu_quiesce_range(s->root, lo, hi);
    mm_changed(s->root, lo, hi, prot);
    for (uintptr_t va = lo; va < hi;) {
        struct region *r = region_find(s->root, va);
        r->prot = prot;
        user_protect(s, r->start, r->end, prot);
        va = r->end;
    }
    region_flag(s, lo, hi, 0, 0);
    return 0;
}

// Change flags of a covered range that starts and ends anywhere, then join
// equal neighbors. False means no memory for a split.
bool region_flag(struct space *s, uintptr_t lo, uintptr_t hi, unsigned set, unsigned clear)
{
    if ((set | clear) && (!split(s, lo) || !split(s, hi)))
        return false;
    struct region *left = lo ? region_find(s->root, lo - 1) : NULL;
    for (uintptr_t va = lo; va < hi;) {
        struct region *r = region_find(s->root, va);
        if (!r)
            break;
        r->flags = (r->flags | set) & ~clear;
        va = r->end;
    }
    struct region *r = left ? left : region_find(s->root, lo);
    while (r && r->start <= hi) {
        uintptr_t end = r->end;
        join_next(r);
        if (r->end == end)
            r = region_find(s->root, end);
    }
    return true;
}

// Names what is mapped in the range, holes are reported at the end.
int region_name(struct space *s, uintptr_t lo, uintptr_t hi, struct area_name *name)
{
    if (!split(s, lo) || !split(s, hi))
        return -ENOMEM;
    bool hole = false;
    for (uintptr_t va = lo; va < hi;) {
        struct region *r = region_after(s->root, va);
        if (!r || r->start >= hi)
            return -ENOMEM;
        if (r->file && r->file->node->sb->kind != SHMFS)
            return -EBADF;
        uintptr_t start = r->start, end = r->end;
        hole |= start > va;
        if (name)
            ref_get(&name->refs);
        area_name_put(r->name);
        r->name = name;
        region_flag(s, start, end, 0, 0);
        va = end;
    }
    return hole ? -ENOMEM : 0;
}

int region_watch(struct space *s, uintptr_t lo, uintptr_t hi, struct uffd *from, struct uffd *to, unsigned flags)
{
    if (!split(s, lo) || (hi < USER_TOP && !split(s, hi)))
        return -ENOMEM;
    for (struct region *r = *regions_of(s->root); r; r = r->next)
        if (r->root == s->root && r->start >= lo && r->end <= hi && (to || r->uffd == from)) {
            r->uffd = to;
            r->flags = (r->flags & ~(R_MISSING | R_GUARD)) | flags;
        }
    if (to)
        region_flag(s, lo, hi, 0, 0);
    return 0;
}

bool region_copy(struct space *dst, struct space *src)
{
    for (struct region *r = *regions_of(src->root); r; r = r->next) {
        if (r->root != src->root)
            continue;
        if (r->flags & (R_NOFORK | R_WIPE))
            user_remove(dst, r->start, r->end);
        if (r->flags & R_NOFORK)
            continue;
        struct region *copy = kmalloc(sizeof *copy);
        if (!copy)
            return false;
        *copy = *r;
        copy->root = dst->root;
        copy->uffd = NULL; // a child would need EVENT_FORK
        copy->flags &= ~(R_MISSING | R_GUARD);
        if (copy->flags & R_LOCKED) // memory locks are not inherited
            copy->flags ^= R_LOCKED | R_KIN;
        hold(copy);
        insert(copy);
    }
    return true;
}

void region_free(struct space *s)
{
    for (struct region **p = regions_of(s->root); *p;) {
        struct region *r = *p;
        if (r->root != s->root) {
            p = &r->next;
            continue;
        }
        *p = r->next;
        discard(r);
    }
}

// Is this inode running from shared pages, or with shared set, mapped shared?
bool region_text(struct inode *n, bool shared)
{
    if (n->swap)
        return true;
    bool found = false;
    for (unsigned part = 0; part < MAP_PARTS && !found; part++) {
        if (!__atomic_load_n(&n->mapped[part], __ATOMIC_RELAXED))
            continue;
        spin_lock(maps_lock(n, part), RANK_MAPS);
        for (struct region *r = n->mapped[part]; r && !found; r = r->peer)
            found = shared ? r->flags & R_SHARED : r->kind == TEXT;
        spin_unlock(maps_lock(n, part));
    }
    return found;
}

// Drop every alias of the file's own frames in this page range, before they
// are freed or replaced. Private copies stay. With lost, the pages will be
// beyond the end of the file, so sleeping calls give up on such buffers.
void region_zap(struct inode *n, size_t lo, size_t hi, bool lost)
{
    lo *= PAGE_SIZE;
    hi = hi > SIZE_MAX / PAGE_SIZE ? SIZE_MAX : hi * PAGE_SIZE;
    if (!n->maps)
        return;
    MAPPED_EACH(r, n) {
        size_t end = r->offset + (r->end - r->start);
        if (end <= lo || r->offset >= hi)
            continue;
        uintptr_t from = r->start + (lo > r->offset ? lo - r->offset : 0);
        uintptr_t to = hi < end ? r->end - (end - hi) : r->end;
        cpu_quiesce_range(r->root, from, to);
        if (lost)
            mm_changed(r->root, from, to, 0);
        struct space s = {.root = r->root};
        user_zap(&s, from, to, true);
    }
}

// Unpin cached file pages nobody locked, continuing behind the space where
// the last call stopped. Their next use is a cheap fault while the block stays
// cached.
unsigned region_unpin(unsigned want)
{
    static uintptr_t seen; // may be gone
    unsigned got = 0;
    struct layout *start = layout_next(NULL), *next;
    while (start && start->root != seen)
        start = layout_next(start);
    if (!(start = layout_next(start))) // behind the last or not found
        start = layout_next(NULL);
    for (struct layout *l = start; l && got < want;) {
        for (struct region *r = l->regions; r; r = r->next) {
            if (!r->file || !r->file->node->ext || (r->flags & R_LOCKED))
                continue;
            cpu_quiesce(r->root);
            struct space s = {.root = r->root};
            got += user_zap(&s, r->start, r->end, true);
        }
        seen = l->root;
        l = (next = layout_next(l)) ? next : layout_next(NULL);
        if (l == start)
            break;
    }
    return got;
}
