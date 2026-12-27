// The stashes of kernel/stash.h: who sets them up and who empties them. Whoever
// needs a count to be exact or a frame to be free holds the kernel lock and
// comes here first, stash_settle for one frame or stash_empty for all.
#include "stash.h"
#include <kernel/boot.h>
#include <kernel/smp.h>
#include <kernel/vfs.h>

struct stash *stashes[MAX_CPUS];

// Without memory for it the CPU counts like everybody did before.
void stash_setup(unsigned cpu)
{
    size_t pages = (sizeof(struct stash) + PAGE_SIZE - 1) / PAGE_SIZE;
    uintptr_t pa = stashes[cpu] ? 0 : alloc_pages(pages);
    if (!pa)
        return;
    memset(direct(pa), 0, pages * PAGE_SIZE);
    stashes[cpu] = direct(pa);
}

// The count goes first, frame_put may come back here through the cache.
static void give(struct spare *e)
{
    unsigned count = e->count;
    e->count = 0;
    while (count--)
        frame_put(e->frame);
}

bool stash_empty(void)
{
    bool any = false;
    for (unsigned cpu = 0; cpu < cpu_count; cpu++) {
        struct stash *s = stashes[cpu];
        if (!s || !s->used)
            continue;
        any = true;
        s->used = false;
        for (unsigned i = 0; i < STASH; i++)
            give(&s->of[i]);
    }
    return any;
}

void stash_settle(size_t frame)
{
    for (unsigned cpu = 0; cpu < cpu_count; cpu++) {
        struct spare *e = stashes[cpu] ? &stashes[cpu]->of[frame % STASH] : NULL;
        if (e && e->count && e->frame == frame)
            give(e);
    }
}
