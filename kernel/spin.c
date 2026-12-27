// The slow side of include/kernel/spin.h and its checks. A sharer that waits
// here holds off everyone who wants the kernel lock, so sections stay short.
#include <kernel/boot.h>
#include <kernel/smp.h>
#include <kernel/spin.h>

// The interrupt that would stop this CPU for a panic is masked, so ask.
static void wait(struct spin *l, unsigned me)
{
    for (unsigned i = 1;; i++) {
        unsigned none = 0;
        // Look before the exchange, which takes the line away from the owner.
        if (!__atomic_load_n(&l->held, __ATOMIC_RELAXED) &&
            __atomic_compare_exchange_n(&l->held, &none, me, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return;
        cpu_relax();
        if (i % 1024)
            continue;
        panic_stop();
        if (i >= 1U << 31)
            panic("spin lock timeout");
    }
}

// The holder of the kernel lock has no company, so a store is enough for it.
// All sharers were gone before it began and see it free when they come back.
bool spin_try(struct spin *l, enum rank r)
{
    unsigned none = 0, me = this_cpu()->id + 1;
    if (cpu_alone()) {
        if (l->held)
            return false;
        l->held = me;
    } else if (!__atomic_compare_exchange_n(&l->held, &none, me, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return false;
    spin_note(l, r, true);
    return true;
}

void spin_lock(struct spin *l, enum rank r)
{
    unsigned none = 0, me = this_cpu()->id + 1;
    spin_note(l, r, false);
    if (cpu_alone() && !l->held)
        l->held = me;
    else if (!__atomic_compare_exchange_n(&l->held, &none, me, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        wait(l, me);
}

void spin_unlock(struct spin *l)
{
    spin_drop(l);
    __atomic_store_n(&l->held, 0, __ATOMIC_RELEASE);
}

#if SPIN_CHECKED
#define DEEP 8
static struct { const struct spin *lock[DEEP]; enum rank rank[DEEP]; unsigned count; } held[MAX_CPUS];

void spin_note(struct spin *l, enum rank r, bool tried)
{
    struct cpu *c = this_cpu();
    unsigned n = held[c->id].count;
    if (cpu_count > 1 && !c->sharing && !cpu_exclusive())
        panic("spin lock without the kernel lock");
    if (!tried && c->user)
        panic("waiting for a spin lock as if in user space");
    if (n == DEEP)
        panic("too many spin locks");
    if (n && !tried && (held[c->id].rank[n - 1] > r ||
                        (held[c->id].rank[n - 1] == r && (r != RANK_INODE || held[c->id].lock[n - 1] >= l))))
        panic("spin lock order");
    held[c->id].lock[n] = l;
    held[c->id].rank[n] = r;
    held[c->id].count = n + 1;
}

void spin_drop(struct spin *l)
{
    unsigned id = this_cpu()->id, n = held[id].count, i = n;
    while (i && held[id].lock[i - 1] != l)
        i--;
    if (!i || l->held != id + 1)
        panic("spin lock of someone else");
    for (; i < n; i++) {
        held[id].lock[i - 1] = held[id].lock[i];
        held[id].rank[i - 1] = held[id].rank[i];
    }
    held[id].count = n - 1;
}

void spin_none(const char *where)
{
    if (held[this_cpu()->id].count)
        panic(where);
}

void spin_assert(const struct spin *l)
{
    if (l->held != this_cpu()->id + 1 && !cpu_exclusive() && cpu_count > 1)
        panic("spin lock not held");
}
#endif
