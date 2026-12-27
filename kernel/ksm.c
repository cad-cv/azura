// Merges equal pages of MADV_MERGEABLE regions, a few per tick. A page whose
// content stayed the same for one pass is looked up among the merged pages and
// then among the candidates of this pass. Every merged frame has a node that
// owns one reference, so a store always copies.
#include <kernel/ksm.h>
#include <kernel/nodefs.h>
#include <kernel/smp.h>

#define CHAINS 1024
#define CANDIDATES 16384
#define STEPS 4096 // leaves looked at per round, most may be empty

struct node { struct node *next; uint64_t sum; uintptr_t pa; };
struct candidate { uint64_t sum; uintptr_t root, va, pa; };
static struct node *chains[CHAINS];
static size_t nodes;

// Exists only while running.
#define FRAMES_MOST (1UL << 24) // with more RAM than 64 GiB frames share the entries
#define FRAMES (RAM_END - RAM_BASE < FRAMES_MOST * PAGE_SIZE ? (RAM_END - RAM_BASE) / PAGE_SIZE : FRAMES_MOST)
static struct work { struct candidate found[CANDIDATES]; uint32_t seen[]; } *work;
#define WORK_SIZE (sizeof *work + FRAMES * sizeof(uint32_t))
#define WORK_PAGES ((WORK_SIZE + PAGE_SIZE - 1) / PAGE_SIZE)

static struct { unsigned task; uintptr_t va; } hand;
enum { RUN, SCAN, SLEEP, PASSES, SHARED_FRAMES, SHARING };
static size_t knobs[] = {[RUN] = 0, [SCAN] = 100, [SLEEP] = 20, [PASSES] = 0};

static uint64_t checksum(uintptr_t pa)
{
    const uint64_t *p = direct(pa);
    uint64_t a = 1, b = 2;
    for (unsigned i = 0; i < PAGE_SIZE / 8; i += 2) {
        a = (a ^ p[i]) * 0x9e3779b97f4a7c15UL;
        b = (b ^ p[i + 1]) * 0xc2b2ae3d27d4eb4fUL;
        a ^= a >> 32;
        b ^= b >> 29;
    }
    a = (a ^ b) * 0x9e3779b97f4a7c15UL;
    return a ^ a >> 32;
}

static bool equal(uintptr_t a, uintptr_t b)
{
    const uint64_t *p = direct(a), *q = direct(b);
    for (unsigned i = 0; i < PAGE_SIZE / 8; i++)
        if (p[i] != q[i])
            return false;
    return true;
}

static struct node *node_of(uintptr_t pa)
{
    if (!nodes || page_refs(pa) < 2)
        return NULL;
    struct node *n = chains[checksum(pa) % CHAINS]; // merged pages never change
    while (n && n->pa != pa)
        n = n->next;
    return n;
}

static void ksm_prune(unsigned chain)
{
    for (struct node **p = &chains[chain], *n; (n = *p);) {
        if (page_refs(n->pa) > 1) {
            p = &n->next;
            continue;
        }
        *p = n->next;
        page_put(n->pa);
        kfree(n);
        nodes--;
    }
}

static struct region *merging(struct space *s, uintptr_t va)
{
    struct region *r = s ? region_find(s->root, va) : NULL;
    return r && (r->flags & R_MERGE) ? r : NULL;
}

static void examine(struct space *s, struct region *r, uintptr_t va, uintptr_t pa)
{
    uint64_t sum = checksum(pa);
    struct node *n = chains[sum % CHAINS];
    for (; n; n = n->next) {
        if (n->pa == pa)
            return;
        if (n->sum == sum && equal(n->pa, pa))
            break;
    }
    if (n) {
        cpu_quiesce_range(s->root, va, va + PAGE_SIZE);
        if (equal(n->pa, pa)) // nobody can store now
            user_share(s, va, n->pa, r->prot);
        return;
    }
    uint32_t *seen = &work->seen[(pa - RAM_BASE) / PAGE_SIZE % FRAMES_MOST];
    if (*seen != (uint32_t)sum) {
        *seen = sum;
        return;
    }
    struct candidate *c = &work->found[sum % CANDIDATES], me = {sum, s->root, va, pa};
    struct space *other = c->sum == sum && c->root ? space_live(c->root) : NULL;
    struct region *q = merging(other, c->va);
    if (!q || c->pa == pa || user_mergeable(other, c->va) != c->pa || !equal(c->pa, pa)) {
        *c = me;
        return;
    }
    cpu_quiesce_range(s->root, va, va + PAGE_SIZE);
    cpu_quiesce_range(other->root, c->va, c->va + PAGE_SIZE);
    if (!equal(c->pa, pa) || !(n = kmalloc(sizeof *n)))
        return;
    *n = (struct node){chains[sum % CHAINS], sum, c->pa};
    chains[sum % CHAINS] = n;
    nodes++;
    page_get(c->pa);
    user_share(other, c->va, c->pa, q->prot);
    user_share(s, va, c->pa, r->prot);
    c->root = 0;
}

static void scan(void)
{
    size_t left = knobs[SCAN];
    for (unsigned steps = STEPS; left && steps; steps--) {
        struct task *t = processes[hand.task];
        bool usable = t && t->proc && t->saved && t == t->proc->head && t->proc->refs;
        struct space *s = usable ? &t->proc->mm->space : NULL;
        struct region *r = s && s->root ? region_after(s->root, hand.va) : NULL;
        while (r && !(r->flags & R_MERGE))
            r = region_after(s->root, r->end);
        if (!r) {
            hand.va = 0;
            if (++hand.task < task_end)
                continue;
            hand.task = 0;
            knobs[PASSES]++;
            memset(work->found, 0, sizeof work->found);
            return;
        }
        uintptr_t va = hand.va > r->start ? hand.va : r->start;
        if (user_hollow(s, va)) {
            hand.va = (va | (HUGE_SIZE - 1)) + 1;
            continue;
        }
        hand.va = va + PAGE_SIZE;
        uintptr_t pa = user_mergeable(s, va);
        if (!pa)
            continue;
        examine(s, r, va, pa);
        left--;
    }
}

void ksm_tick(uint64_t ticks)
{
    size_t every = knobs[SLEEP] / 10;
    if (nodes)
        ksm_prune(ticks % CHAINS);
    if (work && ticks % (every ? every : 1) == 0)
        scan();
}

bool ksm_split(struct space *s, uintptr_t lo, uintptr_t hi)
{
    for (uintptr_t va = lo; nodes && va < hi; va += PAGE_SIZE) {
        if (user_hollow(s, va)) {
            va |= HUGE_SIZE - PAGE_SIZE;
            continue;
        }
        uintptr_t pa = user_mergeable(s, va);
        if (pa && node_of(pa) && !user_alone(s, va, region_find(s->root, va)->prot))
            return false;
    }
    return true;
}

static long set_run(size_t value)
{
    if (value > 2)
        return -EINVAL;
    if (value == 1 && !work) {
        uintptr_t pa = alloc_pages(WORK_PAGES);
        if (!pa)
            return -ENOMEM;
        work = direct(pa);
        memset(work, 0, WORK_SIZE);
    } else if (value != 1 && work) {
        free_pages(physical(work), WORK_PAGES);
        work = NULL;
    }
    knobs[RUN] = value;
    if (value != 2)
        return 0;
    for (unsigned i = 0; i < task_end; i++) {
        struct task *t = processes[i];
        if (!t || !t->proc || !t->saved || t != t->proc->head || !t->proc->refs || !t->proc->mm->space.root)
            continue;
        struct space *s = &t->proc->mm->space;
        for (struct region *r = region_after(s->root, 0); r; r = region_after(s->root, r->end))
            if ((r->flags & R_MERGE) && !ksm_split(s, r->start, r->end))
                return -ENOMEM;
    }
    for (unsigned i = 0; i < CHAINS; i++)
        ksm_prune(i);
    return 0;
}

static void show_knob(struct inode *n)
{
    size_t value = 0;
    if (n->arg < SHARED_FRAMES)
        value = knobs[n->arg];
    else
        for (unsigned i = 0; i < CHAINS; i++)
            for (struct node *p = chains[i]; p; p = p->next) {
                size_t maps = page_refs(p->pa) - 1;
                value += n->arg == SHARING ? (maps ? maps - 1 : 0) : maps > 0;
            }
    emit("%l\n", value);
}

static long set_knob(struct dentry *d, const char *text)
{
    struct inode *n = d->node;
    size_t value = 0;
    if (!*text)
        return -EINVAL;
    for (; *text; text++) {
        if (*text < '0' || *text > '9' || value > 100000000)
            return -EINVAL;
        value = value * 10 + (size_t)(*text - '0');
    }
    if (n->arg == RUN)
        return set_run(value);
    knobs[n->arg] = value;
    return 0;
}

bool ksm_sysfs(struct dentry *root)
{
    struct dentry *dir = node_path(root, "kernel/mm/ksm");
    return node_store(node_file(dir, "run", show_knob, RUN), set_knob) &&
           node_store(node_file(dir, "pages_to_scan", show_knob, SCAN), set_knob) &&
           node_store(node_file(dir, "sleep_millisecs", show_knob, SLEEP), set_knob) &&
           node_file(dir, "full_scans", show_knob, PASSES) &&
           node_file(dir, "pages_shared", show_knob, SHARED_FRAMES) &&
           node_file(dir, "pages_sharing", show_knob, SHARING);
}
