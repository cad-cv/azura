// The lots of all CPUs, see lot.h. Here are the counts of mounts and writers
// and the new inodes, kernel/cache_share.c and ext4_share.c have the rest.
#include "lot.h"
#include <kernel/mount.h>
#include <kernel/share.h>
#include <kernel/smp.h>

static struct lot lots[MAX_CPUS];
bool lots_used;

struct lot *lot_look(void)
{
    return &lots[this_cpu()->id];
}

// cpu_lock waits until no share is left and reads lots_used after that.
struct lot *lot_own(void)
{
    struct lot *l = lot_look();
    if (!l->used) {
        l->used = true;
        if (!__atomic_load_n(&lots_used, __ATOMIC_RELAXED))
            __atomic_store_n(&lots_used, true, __ATOMIC_RELAXED);
    }
    return l;
}

static void enter_names(struct lot *l)
{
    while (l->name_count)
        ext_enter(l->name[--l->name_count]);
}

void lots_fold(void)
{
    lots_used = false;
    for (unsigned i = 0; i < cpu_count; i++) {
        struct lot *l = &lots[i];
        if (!l->used)
            continue;
        l->used = false;
        if (l->mnt)
            l->mnt->refs += l->mounts;
        l->mnt = NULL;
        l->mounts = 0;
        ext_writers += l->writers;
        l->writers = 0;
        enter_names(l);
        ext_fold(l);
        cache_fold(l);
    }
}

// The namespace of a mount holds a count of its own, so while it is in one, a
// sharer never drops the last, no matter what others did not tell yet.
bool mnt_later(struct mount *m, int delta)
{
    if (cpu_exclusive() || !m->ns)
        return false;
    struct lot *l = lot_own();
    if (l->mnt != m) {
        if (l->mnt)
            __atomic_fetch_add(&l->mnt->refs, l->mounts, __ATOMIC_RELEASE);
        l->mnt = m;
        l->mounts = 0;
    }
    l->mounts += delta;
    return true;
}

void files_total(int delta)
{
    if (cpu_exclusive())
        ext_writers += delta;
    else
        lot_own()->writers += delta;
}

void lot_name(struct ext_inode *x)
{
    struct lot *l = lot_own();
    if (l->name_count == LOT_NAMES)
        enter_names(l);
    l->name[l->name_count++] = x;
    // The number of this CPU and the place, which is never zero.
    __atomic_store_n(&x->lot, this_cpu()->id * LOT_NAMES + l->name_count, __ATOMIC_RELAXED);
}

bool lot_mine(struct ext_inode *x)
{
    unsigned at = __atomic_load_n(&x->lot, __ATOMIC_ACQUIRE);
    return !at || (at - 1) / LOT_NAMES == this_cpu()->id;
}

void lot_forget(struct ext_inode *x)
{
    struct lot *l = lot_look();
    unsigned at = (x->lot - 1) % LOT_NAMES;
    struct ext_inode *last = l->name[--l->name_count];
    l->name[at] = last;
    last->lot = x->lot;
    x->lot = 0;
}
