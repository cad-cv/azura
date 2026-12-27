// Sleeping, waking and switching under a share of the kernel lock. Whatever is
// rare is left to kernel/sched.c and the exclusive lock.
#include <kernel/sysno.h>
#include <kernel/cgroup.h>
#include <kernel/disk.h>
#include <kernel/driver.h>
#include <kernel/fast.h>
#include <kernel/net.h>
#include <kernel/signal.h>
#include <kernel/tasks.h>
#include <kernel/smp.h>
#include <kernel/timer.h>
#include <kernel/uring.h>

struct resume { struct frame *frame; uintptr_t root; };

void share_wake(struct task *t)
{
    while (t) {
        struct task *next = t->wait_next;
        t->queue = NULL;
        t->wait_next = NULL;
        t->wake = 0;
        t->wall = false;
        __atomic_store_n(&t->state, READY, __ATOMIC_RELEASE); // now it may run
        task_look(t);
        cpu_offer(t);
        t = next;
    }
}

// Work that next() in kernel/sched.c would do first.
static bool quiet(struct cpu *c)
{
    return !net_pending && !drivers_pending && !power_caller && !cgroup_quotas && !disk_owner && !sched_weighted &&
           !c->debug && !uring_due();
}

// Nothing has to happen before it returns to EL0.
static bool simple(struct task *t)
{
    return !t->thread && !t->vfork_wait && !t->temporary && !t->wake && !t->populate.hi &&
           (t->sleeping == NONE || t->sleeping == RETRY || t->sleeping == CHILD) && !t->bad_buffer && !t->bad_fd &&
           !t->trace.tracer && !t->trace.phase && !t->trace.step && !t->trace.hardware && !t->proc->mm->space.oom;
}

// Take the next READY task behind a slot, that slot last. Other sharers look
// as well, the state decides who gets it. rare tells that next() has to look:
// signals reach sleepers and other CPUs on its way past them, and a task that
// needs more than a switch must not wait for the tick.
//
// Slots may get another task at any time. Memory of tasks is never given back,
// so a stale look is harmless, and what decides is asked once more after the
// exchange, which only succeeds for one that waits to run.
static bool ready(struct cpu *c, struct task *t, bool *rare)
{
    *rare = held(t) ? t->cpu != NULL : (pending(t) & ~t->sigmask) != 0;
    // The lock holder may have woken one that runs already.
    if (*rare || held(t) || t->cpu || __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != READY || !cpu_allowed(t, c->id))
        return false;
    *rare = !simple(t);
    return !*rare;
}

static struct task *claim(struct cpu *c, unsigned last, bool *rare)
{
    *rare = !quiet(c);
    if (*rare)
        return NULL;
    unsigned end = __atomic_load_n(&task_end, __ATOMIC_ACQUIRE);
    for (unsigned at, from = last + 1, to = end, lap = 0; lap < 2;) {
        if (from >= to || (at = look_next(from, to)) == to) {
            lap++;
            from = 0;
            to = last + 1 < end ? last + 1 : end;
            continue;
        }
        from = at + 1;
        struct task *t = __atomic_load_n(&processes[at], __ATOMIC_ACQUIRE);
        enum task_state was = READY;
        if (!t || !t->saved || t->trace.stop)
            continue;
        if (!ready(c, t, rare)) {
            if (*rare)
                return NULL;
            continue;
        }
        if (!__atomic_compare_exchange_n(&t->state, &was, RUNNING, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            continue;
        if (held(t) || (pending(t) & ~t->sigmask) || !cpu_allowed(t, c->id) || !simple(t) || t->trace.stop) {
            __atomic_store_n(&t->state, READY, __ATOMIC_RELEASE);
            *rare = true;
            return NULL;
        }
        task_overlook(t);
        return t;
    }
    return NULL;
}

bool share_fit(struct cpu *c, struct task *t)
{
    return quiet(c) && !held(t) && !(pending(t) & ~t->sigmask) && cpu_allowed(t, c->id) && simple(t) && !t->trace.stop;
}

static void add(uint64_t *sum, uint64_t ns)
{
    __atomic_fetch_add(sum, ns, __ATOMIC_RELAXED); // threads of a process share it
}

static void charge(struct cpu *c, struct task *t, uint64_t now)
{
    uint64_t user = c->left - c->resumed, fast = cpu_fast(c, user), system = now - c->left + fast;
    user -= fast;
    c->fast_ns = 0;
    c->user_ns += user;
    c->system_ns += system;
    t->user_ns += user;
    t->system_ns += system;
    add(&t->proc->user_ns, user);
    add(&t->proc->system_ns, system);
}

void share_charge(struct cpu *c, struct task *t)
{
    uint64_t now = monotonic_ns();
    charge(c, t, now);
    c->left = c->resumed = now;
}

static unsigned run(struct cpu *c, struct task *t, uint64_t now)
{
    sched_picked(t);
    t->cpu = c;
    c->current = t;
    c->system_start = c->resumed = now;
    cpu_attach(c, t->proc->mm->space.root);
    return ENTER_SWITCHED;
}

// c->current is gone and other CPUs may already run it. Wait for a task to run.
static unsigned go_on(struct cpu *c, unsigned slot, uint64_t now)
{
    struct task *best = NULL;
    bool rare = false;
    for (;;) {
        cpu_idle_bit(c, true);
        __atomic_thread_fence(__ATOMIC_SEQ_CST); // before claim reads task_end and look_map
        best = claim(c, slot, &rare); // or whoever comes later sees the bit
        if (best) {
            if (!cpu_idle_bit(c, false))
                wake_idle(); // that offer may have been for another task
            break;
        }
        cpu_unshare(c);
        if (rare || cpu_count < 2 || !cpu_watch(c) || !cpu_share_wait(c)) {
            cpu_lock();
            cpu_idle_bit(c, false);
            c->polling = 0;
            c->idle_ns += monotonic_ns() - now;
            return ENTER_IDLE;
        }
    }
    c->polling = 0;
    uint64_t end = monotonic_ns();
    c->idle_ns += end - now;
    return run(c, best, end);
}

static struct { struct task *next; bool rare; } __attribute__((aligned(64))) plan[MAX_CPUS];

enum share share_switch(struct task *next, bool rare)
{
    unsigned id = this_cpu()->id;
    this_cpu()->current = NULL;
    plan[id].next = next;
    plan[id].rare = rare;
    return SHARE_SWITCH;
}

unsigned share_go(struct cpu *c, unsigned slot)
{
    struct task *next = plan[c->id].next;
    bool rare = plan[c->id].rare;
    if (!next && !rare)
        next = claim(c, slot, &rare);
    if (next)
        return run(c, next, c->left);
    if (!rare && cpu_count > 1)
        return go_on(c, slot, c->left);
    cpu_unshare(c);
    cpu_lock();
    return ENTER_IDLE;
}

// Called with a share on the CPU stack, for a call that found c->stuck.
// ENTER_LOCKED leaves the call to the ordinary path, without a trace.
unsigned handoff(struct cpu *c, struct frame *f)
{
    bool rare;
    struct task *t = c->current, *best = claim(c, t->slot, &rare);
    unsigned slot = t->slot;
    uint64_t now = monotonic_ns();
    if (!best && (cpu_count < 2 || rare)) {
        cpu_unshare(c);
        return ENTER_LOCKED;
    }
    // The SVC starts over once the pipe has changed.
    uint64_t pad = f->pad;
    f->pad = f->x[0];
    f->pc -= CALL_SIZE;
    t->trace.x0 = f->x[0];
    t->sleeping = RETRY;
    t->bad_buffer = false;
    t->saved = f;
    charge(c, t, now); // later another CPU may do that for t
    c->left = c->resumed = now;
    if (!pipe_park(t, c->stuck, f->x[8] == SYS_write, f->x[2])) {
        f->pad = pad;
        f->pc += CALL_SIZE;
        t->sleeping = NONE;
        if (best) { // somebody else may have it
            __atomic_store_n(&best->state, READY, __ATOMIC_RELEASE);
            task_look(best);
            cpu_offer(best);
        }
        cpu_unshare(c);
        return ENTER_LOCKED;
    }
    c->current = NULL; // t may run elsewhere by now
    if (best)
        return run(c, best, now);
    return go_on(c, slot, now);
}

// Off the CPU stack, the share ends in cpu_unlock.
struct resume cpu_switched(void)
{
    struct cpu *c = this_cpu();
    return (struct resume){c->current->saved, c->root};
}
