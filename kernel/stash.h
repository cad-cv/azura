// Spare references to frames of the block cache, a stash per CPU. The pages of
// the same few programs are mapped and unmapped all the time, on all CPUs at
// once, and one count per frame would travel between them. kernel/pages.c.
#pragma once
#include <kernel/mm.h>

#define STASH 1024 // frames, by the low bits of their number
#define SPARES 64  // of one frame at most
// The references are real ones: a frame with spares is neither freed nor evicted.
// Blocks in MAPPED have none, the end of their last mapping must be noticed.
// Under a share only the CPU itself looks at its stash, with IRQs masked. The
// holder of the kernel lock may empty all of them, and taking and passing on
// the lock orders that against all shares, on arm64 too.
struct stash {
    bool used; // since it was last emptied
    struct spare { uint64_t frame : 40, count : 24; } of[STASH];
};
extern struct stash *stashes[];

void stash_setup(unsigned cpu); // before that CPU looks at one
bool stash_empty(void);         // by the holder of the lock, true if there were any
void stash_settle(size_t frame);
void frame_put(size_t frame);   // page_put past the stash
