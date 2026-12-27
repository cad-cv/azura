// Small locks for sharers of the kernel lock, see "Lock order" in
// docs/DECISIONS.md. They exclude sharers from each other. The exclusive holder
// of the kernel lock has no company, so for it all of them count as held.
// make LOCKCHECK=1 and all test kernels check the order and the owners.
#pragma once
#include <arch/cpu.h>

// A lock may only be taken while all locks held on this CPU have a lower rank.
// Two inodes, or several tried epoll sets, go by increasing lock address.
enum rank {
    RANK_INODE = 1,
    RANK_SPACE,
    RANK_TASKS,
    RANK_SIGNAL,
    RANK_WAIT,
    RANK_NAMES,
    RANK_GROUP,
    RANK_JOURNAL,
    RANK_CACHE,
    RANK_BUCKET,
    RANK_MAPS,
    RANK_HEAP,
    RANK_PAGES,
    RANK_POLL
};
struct spin { unsigned held; }; // id of the CPU plus one

#if defined CONFIG_KTEST || defined CONFIG_LOCKCHECK
#define SPIN_CHECKED 1
void spin_note(struct spin *, enum rank, bool tried);
void spin_drop(struct spin *);
void spin_none(const char *where); // nothing may be held here
void spin_assert(const struct spin *); // held by this CPU, or the kernel lock is
#else
#define SPIN_CHECKED 0
static inline void spin_note(struct spin *l, enum rank r, bool tried) { (void)l, (void)r, (void)tried; }
static inline void spin_drop(struct spin *l) { (void)l; }
static inline void spin_none(const char *where) { (void)where; }
static inline void spin_assert(const struct spin *l) { (void)l; }
#endif
// Never while cpu->user is set: someone may hold it and wait for this CPU.
void spin_lock(struct spin *, enum rank);
bool spin_try(struct spin *, enum rank);
void spin_unlock(struct spin *);
