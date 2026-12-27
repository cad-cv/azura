// Page faults and system calls that run under a share of the kernel lock from
// cpu_enter, see "Lock order" in docs/DECISIONS.md. A handler that meets
// anything rare returns SHARE_LEAVE before it has changed anything a second run
// would notice. The ordinary path then does the call with the lock.
#pragma once
#include <kernel/user.h>

struct cpu;
// SWITCH: the caller sleeps or is gone, see share_switch. RELOAD: it goes on
// with another frame or space.
enum share { SHARE_LEAVE, SHARE_DONE, SHARE_SWITCH, SHARE_RELOAD };
typedef enum share share_call(struct task *, struct frame *);
unsigned share_enter(struct cpu *, struct frame *, uint64_t kind); // one of ENTER_*
bool share_calm(struct task *); // nobody wants anything from it before EL0

// Run something once nobody holds a share any more, with the kernel lock held.
// That is also when memory other sharers may still look at can be freed.
void share_later(void (*)(void *), void *);
void share_settle(void); // for the holder of the lock, runs all of that

// Sharers count many things for themselves, see kernel/lot.c. Whoever takes the
// kernel lock folds that into the common state before it looks at anything.
extern bool lots_used;
void lots_fold(void);

// kfree for memory that others may still look at without a lock, once no share is
// left that began before. Call retire_room before the handler looks anything
// up. If it says no, leave: the ordinary path does without.
bool retire_room(unsigned count);
void retire(void *);
void retire_flush(void); // for the holder of the kernel lock

share_call close_shared, open_shared, write_shared, unlink_shared;
share_call fault_shared, clone_shared, exit_shared, wait_shared, exec_shared, futex_shared;
share_call share_map, share_edit, share_break, share_advise;
