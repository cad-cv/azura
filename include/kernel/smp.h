// Per-CPU state and the kernel lock. EL0 runs in parallel, EL1 is serialized.
// cpu_quiesce and evict stop other CPUs before tables or tasks change.
#pragma once
#include <kernel/user.h>
#include <kernel/irq.h>
#include <arch/cpu.h>

struct cpu { // aligned, so that CPUs do not write to the same cache line
    uintptr_t stack;       // top of the idle stack, offset 0 in vectors.S and boot.S
    struct arch_cpu arch;  // what the assembly keeps here
    struct task *current;  // stolen by evict while this CPU waits for the lock
    struct frame *frame;   // last EL0 entry, valid once user is clear
    uint64_t kind, esr;
    uintptr_t root;        // user tables while user is set
    bool stale;            // the loaded tables changed, flush before EL0 runs again
    unsigned user;         // EL0 may run
    unsigned id, online;
    bool debug, points;    // debug registers in use, breakpoints loaded
    bool entered;          // from EL0, which set system_start
    unsigned polling;      // idle but watching idle_map, needs no kick
    uint64_t resumed, left, system_start;
    uint64_t user_ns, system_ns, idle_ns;
    bool open;             // does not hold the kernel lock, false at boot
    unsigned sharing;      // reads kernel state, whoever takes the lock waits
    bool retry;            // the lock was busy for a call of kernel/fast.c
    struct file *stuck;    // or the pipe that it has to sleep on
    unsigned calls;        // of kernel/fast.c, timed now and then
    uint64_t fast_ns;      // estimate for them, still to be charged
} __attribute__((aligned(128)));
extern struct cpu cpus[MAX_CPUS];
extern unsigned cpu_count;

// A parked disk syscall can resume on another CPU. Never cache this.
static inline struct cpu *this_cpu(void)
{
    return cpu_self();
}

// This CPU has the kernel to itself: it holds the lock, not just a share.
static inline bool cpu_exclusive(void)
{
    return !this_cpu()->open;
}

// Nobody else is in the kernel, so counts and locks need no atomic operations.
static inline bool cpu_alone(void)
{
    return cpu_exclusive() || cpu_count == 1;
}

// Fast calls since the task came back count as system time.
static inline uint64_t cpu_fast(const struct cpu *c, uint64_t elapsed)
{
    return c->fast_ns < elapsed ? c->fast_ns : elapsed;
}

// How cpu_enter ends. IDLE: evict took the task meanwhile, or it sleeps. DONE:
// the call is over, without the lock and with the tables back. SWITCHED:
// another task goes on, see cpu_switched, and a share is still held.
enum { ENTER_IDLE, ENTER_LOCKED, ENTER_DONE, ENTER_SWITCHED = 4 };
void smp_prepare(void);
void smp_start(void);
bool cpu_prepare(struct cpu *); // what the architecture has to allocate
bool cpu_lock(void);
void cpu_unlock(void);
bool cpu_share(struct cpu *);
bool cpu_share_wait(struct cpu *);
void cpu_unshare(struct cpu *);
void cpu_charge_user(struct cpu *, struct task *);
void cpu_idle_wait(void);
void cpu_kick(unsigned id);
void cpu_stop(uintptr_t root);
void cpu_quiesce(uintptr_t root);
void cpu_quiesce_range(uintptr_t root, uintptr_t start, uintptr_t end);
void cpu_forget(uintptr_t root);
void cpu_load(uintptr_t root);
void cpu_attach(struct cpu *, uintptr_t root); // the same under a share, sets user
void evict(struct task *);
void evict_group(struct task *);
void wake_idle(void);
void cpu_offer(struct task *); // the same for one task that a sharer woke
bool cpu_watch(struct cpu *);      // idle for a moment, for kernel/handoff.c
bool cpu_idle_bit(struct cpu *, bool on);
bool cpu_allowed(struct task *, unsigned id);
void cpu_dump(void);
long affinity_call(struct task *, uint64_t *);
long cpu_on(unsigned id, uintptr_t entry, uintptr_t context);
void timer_cpu(void);
