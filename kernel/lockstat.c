// Counters of make LOCKSTAT=1. cpu_enter names the reason, cpu_lock and
// cpu_unlock measure. The holder alone writes them, so they need no atomics.
#include <kernel/lockstat.h>
#ifdef CONFIG_LOCKSTAT
#include <kernel/smp.h>

static struct { uint64_t count, waited, wait, hold; } keys[LOCK_KEYS];
static struct { unsigned key; uint64_t taken; } mine[MAX_CPUS];

void lockstat_key(struct cpu *c, uint64_t kind, const struct frame *f)
{
    unsigned class = c->esr >> 26 & 63;
    mine[c->id].key = kind ? LOCK_IRQ : !f ? LOCK_IDLE : class == 0x15 ? f->x[8] & 511 : 512 + class;
}

void lockstat_taken(struct cpu *c, uint64_t start, bool waited)
{
    unsigned key = mine[c->id].key;
    mine[c->id].taken = monotonic_ns();
    keys[key].count++;
    keys[key].waited += waited;
    keys[key].wait += mine[c->id].taken - start;
}

void lockstat_dropped(struct cpu *c)
{
    keys[mine[c->id].key].hold += monotonic_ns() - mine[c->id].taken;
}

bool lockstat_line(unsigned key, uint64_t v[4])
{
    v[0] = keys[key].count;
    v[1] = keys[key].waited;
    v[2] = keys[key].wait;
    v[3] = keys[key].hold;
    return v[0];
}
#endif
