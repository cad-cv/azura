// retire frees memory that sharers of the kernel lock took out of a list while
// others may still be reading it without a lock. Every CPU collects such blocks
// and frees a batch once all shares are over that ran when it was complete.
#include <kernel/boot.h>
#include <kernel/share.h>
#include <kernel/smp.h>
#include <kernel/vfs.h>

#define BATCH 48
static struct bin {
    unsigned count, waiting; // in fresh and in old
    void *fresh[BATCH], *old[BATCH];
    struct cpuset busy;      // CPUs that may still look at old
} __attribute__((aligned(128))) bins[MAX_CPUS];

static void drop(void **v, unsigned *count)
{
    while (*count)
        kfree(v[--*count]);
}

// A CPU is done with old once it was seen without a share. The acquire half
// puts all its reads before the kfree here.
static bool done(struct bin *b)
{
    bool left = false;
    for (unsigned w = 0; w < (cpu_count + 63) / 64; w++) {
        for (uint64_t bits = b->busy.word[w]; bits; bits &= bits - 1)
            if (!__atomic_load_n(&cpus[w * 64 + __builtin_ctzl(bits)].sharing, __ATOMIC_ACQUIRE))
                b->busy.word[w] &= ~(bits & -bits);
        left |= b->busy.word[w];
    }
    return !left;
}

// All of fresh was taken out of its lists. The fence puts these stores before
// the look at sharing, cpu_share has one between its store to sharing and its
// first read. So a CPU either counts as busy here or cannot find them.
static void turn(struct bin *b)
{
    memcpy(b->old, b->fresh, b->count * sizeof *b->old);
    b->waiting = b->count;
    b->count = 0;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    unsigned me = this_cpu()->id;
    for (unsigned i = 0; i < cpu_count; i++) {
        uint64_t bit = 1UL << i % 64, *word = &b->busy.word[i / 64];
        *word = i != me && __atomic_load_n(&cpus[i].sharing, __ATOMIC_ACQUIRE) ? *word | bit : *word & ~bit;
    }
}

bool retire_room(unsigned count)
{
    struct bin *b = &bins[this_cpu()->id];
    if (b->waiting && done(b))
        drop(b->old, &b->waiting);
    if (b->count + count <= BATCH)
        return true;
    if (b->waiting)
        return false;
    turn(b);
    return true;
}

void retire(void *p)
{
    struct bin *b = &bins[this_cpu()->id];
    if (cpu_alone())
        kfree(p);
    else if (b->count == BATCH)
        panic("retire without retire_room");
    else
        b->fresh[b->count++] = p;
}

void retire_flush(void)
{
    for (unsigned i = 0; i < cpu_count; i++) {
        drop(bins[i].fresh, &bins[i].count);
        drop(bins[i].old, &bins[i].waiting);
    }
}
