// Swap areas and the pages on their way to or from them, kernel/swap.c and
// kernel/swapfile.c. A swapped leaf holds an entry: SWAPPED, the area and the
// slot. arch/common/visit.c finds victims and puts entries into tables.
#pragma once
#include <kernel/disk.h>

#define SWAP_AREAS 8
#define SWAPPED 4UL // with the two low bits clear, so the MMU sees no page
#define SWAP_ENTRY 0x0000fffffffff704UL // slot, area and marker, without software bits
#define SWAP_RUN DISK_SEGMENTS

struct swap_run { unsigned slot, count; size_t block; };
struct swap_area {
    struct dentry *file; // NULL in a free entry
    unsigned pages, used, next; // page 0 is the header
    int prio;
    unsigned leaving; // tid of the swapoff at work
    unsigned scan_task;
    uintptr_t scan_va;
    uint16_t *counts; // leaves per slot, SWAP_BAD for unusable ones
    unsigned counts_pages;
    struct swap_run *runs;
    unsigned nruns, last;
    const struct cdev *dev; // a raw partition, otherwise blocks of the volume
};
#define SWAP_BAD 0xffff
extern struct swap_area swap_areas[SWAP_AREAS];
extern bool swap_active;
extern struct swap_stats { uint64_t in, out; } swap_stats;

uint64_t swap_evict(uintptr_t pa); // entry for one leaf of this page, 0 without room
void swap_flush(void);             // submit what swap_evict collected
void swap_put(uint64_t entry);     // a leaf with this entry is gone
void swap_dup(uint64_t entry);
int swap_in(struct space *, struct region *, uintptr_t va, unsigned need, struct task *);
void swap_load(struct space *, uintptr_t va);
bool swap_out(bool force);         // true if pages are on their way out
bool swap_wait(struct task *);     // after swap_out, false if nothing can free memory
bool swap_range(struct task *, struct space *, uintptr_t lo, uintptr_t hi);
bool swap_ready(struct task *);
void swap_tick(void);
bool swap_busy(struct swap_area *);
void swap_drop(struct swap_area *); // forget resident pages without entries
size_t swap_total(void), swap_free(void);
long swap_call(struct task *, uint64_t *);
void swap_proc(void);
bool swap_device(void); // a swap area uses the raw volume

// arch/common/visit.c
struct sweep { struct space *s; unsigned budget, taken; bool force, sole, full; }; // sole: skip pages with other leaves
void user_sweep(struct sweep *, uintptr_t *va, uintptr_t end); // moves va behind the last leaf seen
uintptr_t user_swapped(uintptr_t root, uintptr_t va, uintptr_t end, unsigned area); // 0 if none
