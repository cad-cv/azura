// Single step and hardware breakpoints for traced programs. debug_load runs
// before each return to user space, regset.c checks what a tracer asks for.
#include <kernel/smp.h>
#include <kernel/vfs.h>

unsigned debug_count(bool watch)
{
    (void)watch;
    return 4; // one set for both kinds
}

// Call when the task needs debugging or this CPU last ran one that did.
void debug_load(struct task *t)
{
    struct cpu *c = this_cpu();
    struct trace *d = &t->trace;
    // A rewound SYSCALL has not executed yet, stepping it again is no progress.
    if (d->step && (d->phase == ENTRY || rewound(t)))
        t->saved->psr |= SINGLE_STEP;
    if (d->hardware || c->points) {
        struct hw_point *p = d->hw[0];
        asm volatile("mov %0, %%dr7" :: "r"(0x400UL));
        if (d->hardware) {
            asm volatile("mov %0, %%dr0\n mov %1, %%dr1\n mov %2, %%dr2\n mov %3, %%dr3"
                         :: "r"(p[0].addr), "r"(p[1].addr), "r"(p[2].addr), "r"(p[3].addr));
            asm volatile("mov %0, %%dr6\n mov %1, %%dr7" :: "r"(0xffff0ff0UL), "r"(p[5].addr | 0x400));
        }
    }
    c->points = d->hardware;
    c->debug = d->step || d->hardware;
}

void debug_clear(struct task *t)
{
    memset(t->trace.hw, 0, sizeof t->trace.hw);
    t->trace.hardware = false;
}
