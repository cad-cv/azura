// Single step and hardware breakpoints for traced EL0 code. debug_load runs before each return to EL0.
#include <kernel/smp.h>
#include <kernel/vfs.h>

#define EACH(m) m(0) m(1) m(2) m(3) m(4) m(5)

unsigned debug_count(bool watch)
{
    uint64_t features;
    asm volatile("mrs %0, id_aa64dfr0_el1" : "=r"(features));
    unsigned n = (features >> (watch ? 20 : 12) & 15) + 1;
    return n > HW_USED ? HW_USED : n;
}

static void point(bool watch, unsigned i, struct hw_point p)
{
    // PMC 0b10 matches EL0 only. The tracer chose size, type and enable.
    uint64_t control = p.ctrl & 1 ? (p.ctrl & 0x1ff9) | 4 : 0;
    switch (watch ? i + 8 : i) {
#define BREAK(n) \
    case n: asm volatile("msr dbgbvr" #n "_el1, %0\n msr dbgbcr" #n "_el1, %1" ::"r"(p.addr), "r"(control)); break;
#define WATCH(n) \
    case n + 8: asm volatile("msr dbgwvr" #n "_el1, %0\n msr dbgwcr" #n "_el1, %1" ::"r"(p.addr), "r"(control)); break;
        EACH(BREAK)
        EACH(WATCH)
    }
}

// Call when the task needs debugging or this CPU last ran one that did.
void debug_load(struct task *t)
{
    struct cpu *c = this_cpu();
    struct trace *d = &t->trace;
    // A rewound SVC has not executed yet, stepping it again is no progress.
    if (d->step && (d->phase == ENTRY || rewound(t)))
        t->saved->psr |= SINGLE_STEP;
    uint64_t control;
    asm volatile("msr oslar_el1, xzr\n mrs %0, mdscr_el1" : "=r"(control));
    control &= ~(1UL | 1UL << 15);
    if (d->hardware || c->points)
        for (int watch = 0; watch < 2; watch++)
            for (unsigned i = 0; i < debug_count(watch); i++)
                point(watch, i, d->hw[watch][i]);
    c->points = d->hardware;
    c->debug = d->step || d->hardware;
    asm volatile("msr mdscr_el1, %0\n isb" :: "r"(control | (d->step ? 1 : 0) | (d->hardware ? 1UL << 15 : 0)));
}

void debug_clear(struct task *t)
{
    memset(t->trace.hw, 0, sizeof t->trace.hw);
    t->trace.hardware = false;
}
