// What kernel/process.c and the calls under a share of the kernel lock
// (kernel/fork_fast.c, exit_fast.c, exec_fast.c) have in common.
#pragma once
#include <kernel/share.h>
#include <kernel/signal.h>
#include <kernel/spin.h>

// For sharers: slots, processes[], numbers, parents, children and siblings, the
// states of processes that end or wait for a child, cgroup counts.
extern struct spin tasks_lock;
static inline void tasks_enter(void) { spin_lock(&tasks_lock, RANK_TASKS); }
static inline void tasks_leave(void) { spin_unlock(&tasks_lock); }

// Set when a process stops or gets a tracer. Only a search that finds none
// clears them, so false spares everyone the search.
extern bool tasks_stopped, tasks_traced;

bool slot_ready(unsigned slot); // memory for its task
struct task *slot_task(unsigned slot);
unsigned task_reserve(unsigned *tid); // under the lock, 0: leave it to clone_task
void task_unreserve(unsigned slot);   // under the lock, its number stays unused
struct process *slot_process(unsigned slot);
bool task_prepare(struct task *, unsigned slot, struct task *parent); // all that nobody else sees
void task_publish(struct task *, unsigned slot, struct task *parent, enum task_state); // under the lock
void task_unlink(struct task **link); // of the parent's list, a zombie that nobody watches, under the lock
void thread_prepare(struct task *, unsigned slot, struct task *creator, const struct frame *, uintptr_t stack);
void thread_publish(struct task *); // under the lock
enum share thread_start(struct task *creator, struct frame *); // for clone_shared, all flags are known
enum share thread_end(struct task *);                         // for exit_shared
bool robust_empty(struct task *, struct space *);             // the list of mutexes, with the lock of the space
int wait_status(struct task *);       // of a zombie

// The last thing a share handler does whose caller sleeps or is gone: return
// share_switch(). next, if any, is RUNNING already and nobody else has it. rare
// asks for a turn of the kernel lock before anything else.
enum share share_switch(struct task *next, bool rare);
// Under the lock, for one that slept. True: it is RUNNING and goes on right here.
bool rouse(struct cpu *, struct task *, bool here);
bool share_fit(struct cpu *, struct task *); // may go on right here
void share_charge(struct cpu *, struct task *); // before others may look at it or run it
unsigned share_go(struct cpu *, unsigned slot); // what share_enter does then
