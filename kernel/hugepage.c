// Which anonymous faults get a 2 MiB block. Regions with MADV_HUGEPAGE always
// do. Others only once memory fills in order, so that a sparse mapping stays
// small. The mode is in /sys/kernel/mm/transparent_hugepage/enabled.
#include <kernel/cgroup.h>
#include <kernel/nodefs.h>
#include <kernel/smp.h>

#define PLENTY 16384 // free pages below which nobody gets a block unasked
#define SCARCE 2048

enum { ALWAYS, MADVISE, NEVER };
static unsigned mode;
struct huge_stats huge_stats;

// Fill the block around va if that is allowed and useful.
bool huge_fault(struct space *s, struct region *r, uintptr_t va, unsigned need)
{
    uintptr_t base = va & ~(HUGE_SIZE - 1);
    bool asked = r->flags & R_HUGE;
    if (base < r->start || r->end - base < HUGE_SIZE || r->end < base || mode == NEVER || (r->prot & 6) != 2 ||
        (r->flags & R_NOHUGE) || !(asked || (need & 2)))
        return false;
    if (!asked && (mode != ALWAYS || base == r->start || !(user_allows(s, base - PAGE_SIZE) & 2)))
        return false;
    if (!pages_plenty(asked ? SCARCE : PLENTY) || !user_hollow(s, va))
        return false;
    if (cgroup_bounded && cgroup_full(this_cpu()->current, HUGE_SIZE / PAGE_SIZE))
        return false; // single pages may still fit
    uintptr_t pa = huge_alloc();
    if (!pa)
        return false;
    for (size_t i = 0; i < HUGE_SIZE; i += PAGE_SIZE)
        page_zero(direct(pa + i));
    if (!user_block_map(s, base, pa, r->prot)) {
        huge_put(pa);
        return false;
    }
    huge_stats.filled++;
    if (cgroup_bounded)
        cgroup_spend(this_cpu()->current, HUGE_SIZE / PAGE_SIZE);
    return true;
}

static void show_mode(struct inode *n)
{
    (void)n;
    static const char *text[] = {"[always] madvise never\n", "always [madvise] never\n", "always madvise [never]\n"};
    emit("%s", text[mode]);
}

static long set_mode(struct dentry *d, const char *text)
{
    (void)d;
    static const char *names[] = {"always", "madvise", "never"};
    for (unsigned i = 0; i < 3; i++)
        if (same(text, names[i])) {
            mode = i;
            return 0;
        }
    return -EINVAL;
}

static void show_size(struct inode *n)
{
    (void)n;
    emit("%l\n", HUGE_SIZE);
}

bool huge_sysfs(struct dentry *root)
{
    struct dentry *dir = node_path(root, "kernel/mm/transparent_hugepage");
    return node_store(node_file(dir, "enabled", show_mode, 0), set_mode) &&
           node_file(dir, "hpage_pmd_size", show_size, 0);
}
