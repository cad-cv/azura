// Secondary CPU startup, the ticket kernel lock and cross-CPU stops.
// smp_start runs once from run_tasks. cpu_enter is the EL0 entry gate.
#include "stash.h"
#include <kernel/sysno.h>
#include <kernel/ns.h>
#include <kernel/uring.h>
#include <kernel/smp.h>
#include <kernel/fast.h>
#include <kernel/boot.h>
#include <kernel/signal.h>
#include <kernel/vfs.h>
#include <kernel/disk.h>
#include <kernel/lockstat.h>
#include <kernel/share.h>
#include <kernel/spin.h>

_Static_assert(offsetof(struct cpu, stack) == 0, "vectors.S layout");
struct cpu cpus[MAX_CPUS];
unsigned cpu_count = 1;
static unsigned next_ticket, serving, prepared;
static uint64_t idle_map[(MAX_CPUS + 63) / 64];
static uintptr_t loaded[MAX_CPUS]; // tables the TLB of each CPU may hold entries of
static int holder = -1;

#define LOAD(p) __atomic_load_n(p, __ATOMIC_ACQUIRE)
#define STORE(p, v) __atomic_store_n(p, v, __ATOMIC_RELEASE)
#define LOCKUP_NS 20000000000UL
#define CPU_WORDS ((cpu_count + 63) / 64)
#define BIT(id) (1UL << (id) % 64)

static bool idle(unsigned id)
{
    return LOAD(&idle_map[id / 64]) & BIT(id);
}

static void idle_set(unsigned id)
{
    __atomic_fetch_or(&idle_map[id / 64], BIT(id), __ATOMIC_SEQ_CST);
}

// True if it was set.
static bool idle_clear(unsigned id)
{
    return __atomic_fetch_and(&idle_map[id / 64], ~BIT(id), __ATOMIC_SEQ_CST) & BIT(id);
}

void cpu_dump(void)
{
    for (unsigned i = 0; i < cpu_count; i++) {
        struct cpu *c = &cpus[i];
        struct task *t = c->current;
        print("cpu=");
        hex(i);
        print(LOAD(&holder) == (int)i ? " holder" : idle(i) ? " idle" : c->user ? " user" : " entry");
        print(" tid=");
        hex(t ? t->tid : 0);
        print(" kind=");
        hex(c->kind);
        print("\n");
    }
}

// The lock is unavailable here, so report without touching shared state. A
// holder that is still busy cannot be stopped, name what it is working on.
static _Noreturn void lockup(const char *what)
{
    uint64_t now = monotonic_ns();
    panic_claim();
    print("[smp] lockup cpu=");
    hex(this_cpu()->id);
    print("\n");
    cpu_dump();
    int id = LOAD(&holder);
    if (id >= 0) {
        struct cpu *c = &cpus[id];
        print("[smp] held by cpu=");
        hex(id);
        print(" ms=");
        hex((now - c->system_start) / 1000000);
        if (c->current && !c->kind && c->frame) {
            print(" pc=");
            hex(c->frame->pc);
            print(" x8=");
            hex(c->frame->x[8]);
        }
        print("\n");
    }
    panic(what);
}

// Exceptions taken at EL1 run with the lock already held by this CPU. False if
// the lock was free. Reading the clock is slow in a virtual machine and takes
// time from the holder there, so most rounds of the wait go without.
bool cpu_lock(void)
{
    int me = this_cpu()->id;
    if (__atomic_load_n(&holder, __ATOMIC_RELAXED) == me)
        return false;
#ifdef CONFIG_LOCKSTAT
    uint64_t asked = monotonic_ns();
#endif
    unsigned ticket = __atomic_fetch_add(&next_ticket, 1, __ATOMIC_RELAXED);
    bool wait = LOAD(&serving) != ticket;
    uint64_t start = wait ? monotonic_ns() : 0;
    // Far back in the queue look less often, every look takes the line away
    // from the CPU that is about to pass the lock on.
    for (unsigned i = 1, ahead; (ahead = ticket - LOAD(&serving)); i++) {
        cpu_pause();
        for (unsigned n = (ahead < 64 ? ahead : 64) * 8 - 8; n; n--)
            cpu_relax();
        panic_stop();
        if (i % 1024)
            continue;
        // processes[0] is empty between runs, when CPU 0 keeps the lock.
        if (monotonic_ns() - start > LOCKUP_NS) {
            if (__atomic_load_n(&processes[0], __ATOMIC_RELAXED))
                lockup("kernel lock timeout");
            start = monotonic_ns();
        }
    }
    __atomic_store_n(&holder, me, __ATOMIC_RELAXED);
    // Either this sees a sharer or the sharer sees the ticket.
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (unsigned i = 0; i < cpu_count; i++)
        for (unsigned n = 1; LOAD(&cpus[i].sharing); n++) {
            panic_stop();
            if (n % 1024)
                continue;
            start = start ? start : monotonic_ns();
            if (monotonic_ns() - start > LOCKUP_NS)
                lockup("CPU kept its share of the kernel lock");
        }
    this_cpu()->open = false;
    if (lots_used)
        lots_fold();
#ifdef CONFIG_LOCKSTAT
    lockstat_taken(this_cpu(), asked, wait);
#endif
    return wait;
}

// Sharers run next to each other but never next to a holder of the lock. They
// do not wait here, since EL0 may count as running and a holder may want it
// stopped. IRQs stay masked until cpu_unshare.
bool cpu_share(struct cpu *c)
{
    __atomic_store_n(&c->sharing, 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (LOAD(&serving) == LOAD(&next_ticket))
        return true;
    STORE(&c->sharing, 0);
    return false;
}

// The same after everyone who queued up earlier had a turn.
bool cpu_share_wait(struct cpu *c)
{
    unsigned last = LOAD(&next_ticket);
    for (unsigned i = 1; (int)(LOAD(&serving) - last) < 0; i++) {
        cpu_pause();
        panic_stop();
        if (!(i % (1u << 24)))
            return false; // the queue for the lock detects lockups
    }
    return cpu_share(c);
}

void cpu_unshare(struct cpu *c)
{
    STORE(&c->sharing, 0);
}

// Only call after leaving every task stack that another CPU might resume.
void cpu_unlock(void)
{
    panic_stop();
    struct cpu *c = this_cpu();
    if (c->sharing) { // after a handoff
        cpu_unshare(c);
        return;
    }
    lockstat_dropped(c);
    c->open = true;
    __atomic_store_n(&holder, -1, __ATOMIC_RELAXED);
    STORE(&serving, serving + 1);
    cpu_wake();
}

void cpu_kick(unsigned id)
{
    kick_prepare();
    gic_sgi(id);
}

// Entered from EL0 on the CPU stack, with the frame saved and user tables
// detached. The result is one of enum ENTER_*.
unsigned cpu_enter(struct frame *f, uint64_t kind)
{
    struct cpu *c = this_cpu();
    c->frame = f;
    c->kind = kind;
    c->esr = frame_syndrome(f, NULL);
    c->left = monotonic_ns();
    lockstat_key(c, kind, f);
    STORE(&c->user, 0);
    unsigned how = c->retry && !kind ? fast_shared(c, f) : share_enter(c, f, kind);
    if (how != ENTER_LOCKED)
        return how;
    c->system_start = cpu_lock() ? monotonic_ns() : c->left;
    c->entered = c->current != NULL;
    return c->current ? ENTER_LOCKED : ENTER_IDLE;
}

static void halted(struct cpu *c)
{
    uint64_t start = monotonic_ns();
    while (LOAD(&c->user))
        if (monotonic_ns() - start > LOCKUP_NS)
            lockup("CPU ignored a stop request");
}

// Prepare to enter EL0 with these tables. Anything that changed a live leaf
// went through cpu_quiesce, so an unmarked TLB is still accurate.
void cpu_load(uintptr_t root)
{
    struct cpu *c = this_cpu();
    if (loaded[c->id] == root && !c->stale)
        return;
    tlb_flush_user(root);
    loaded[c->id] = root;
    c->stale = false;
}

// The same for a sharer. It must not hold a spin lock and has to be on its way
// to EL0. cpu_stop of another sharer stores changing before it looks at user,
// this stores user before it looks at changing, so one of them sees the other.
// Until the change is over nobody enters. Only then does the changer's mark in
// stale count, which cpu_load takes last.
void cpu_attach(struct cpu *c, uintptr_t root)
{
    struct layout *l = layout_of(root);
    spin_none("to user space with a spin lock");
    if (loaded[c->id] != root) {
        c->stale = true;
        STORE(&loaded[c->id], root);
    }
    c->root = root;
    for (;;) {
        STORE(&c->user, 1);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (!LOAD(&l->changing))
            break;
        STORE(&c->user, 0);
        for (unsigned i = 1; LOAD(&l->changing); i++) {
            cpu_relax();
            if (!(i % 1024))
                panic_stop();
        }
    }
    cpu_load(root);
}

// The tables are about to be freed and their root may be reused.
void cpu_forget(uintptr_t root)
{
    for (unsigned i = 0; i < cpu_count; i++)
        if (LOAD(&loaded[i]) == root)
            __atomic_store_n(&cpus[i].stale, true, __ATOMIC_RELAXED);
}

// Stop EL0 from using these tables until the caller drops the kernel lock, or
// for a sharer the lock of the space.
void cpu_stop(uintptr_t root)
{
    struct cpuset stopped;
    struct cpu *me = this_cpu();
    for (unsigned w = 0; w < CPU_WORDS; w++)
        stopped.word[w] = 0;
    if (!cpu_exclusive()) {
        struct layout *l = layout_of(root);
        spin_assert(&l->lock);
        __atomic_store_n(&l->changing, 1, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_SEQ_CST); // see cpu_attach
    }
    for (unsigned i = 0; i < cpu_count; i++) {
        struct cpu *c = &cpus[i];
        if (LOAD(&loaded[i]) != root || c == me || !LOAD(&c->user) || c->root != root)
            continue;
        cpu_kick(i);
        stopped.word[i / 64] |= BIT(i);
    }
    for (unsigned w = 0; w < CPU_WORDS; w++)
        for (uint64_t bits = stopped.word[w]; bits; bits &= bits - 1)
            halted(&cpus[w * 64 + __builtin_ctzl(bits)]);
}

// The same before a change. Every CPU that ran them flushes in cpu_load before
// it does so again. Call this under the same lock hold as the change. The mark
// comes last, a CPU that was still on its way out would use it up too early.
void cpu_quiesce(uintptr_t root)
{
    cpu_stop(root);
    cpu_forget(root);
}

// The same for a known range. Drop a few pages from the local TLB at once
// instead of everything on the way out. No walk can bring them back before
// the change, since user tables are detached.
void cpu_quiesce_range(uintptr_t root, uintptr_t start, uintptr_t end)
{
    struct cpu *c = this_cpu();
    bool keep = loaded[c->id] == root && !c->stale && end - start <= 32 * PAGE_SIZE;
    cpu_quiesce(root);
    if (!keep)
        return;
    tlb_flush_pages(start, end);
    c->stale = false;
}

void cpu_charge_user(struct cpu *c, struct task *t)
{
    uint64_t elapsed = c->left - c->resumed, fast = cpu_fast(c, elapsed);
    c->fast_ns = 0;
    elapsed -= fast;
    c->user_ns += elapsed;
    t->user_ns += elapsed;
    t->proc->user_ns += elapsed;
    c->system_ns += fast;
    t->system_ns += fast;
    t->proc->system_ns += fast;
}

// Turn a task running elsewhere into an ordinary preempted task. An SVC
// waiting for the lock has had no effect yet, so rewind and reissue it.
void evict(struct task *t)
{
    struct cpu *c = t->cpu;
    if (!c || c == this_cpu())
        return;
    if (LOAD(&c->user)) {
        cpu_kick(c->id);
        halted(c);
    }
    t->saved = c->frame;
    if (!c->kind && c->esr >> 26 == 0x15) {
        t->saved->pc -= CALL_SIZE;
        if (t->trace.step)
            t->saved->psr |= SINGLE_STEP;
    }
    cpu_charge_user(c, t);
    if (t->state == RUNNING)
        task_ready(t);
    t->cpu = NULL;
    c->current = NULL;
}

void evict_group(struct task *t)
{
    TASK_EACH(i)
        if (processes[i] && processes[i] != t && processes[i]->proc == t->proc)
            evict(processes[i]);
}

bool cpu_allowed(struct task *t, unsigned id)
{
    return !t->pinned || (t->affinity.word[id / 64] & BIT(id));
}

// Get an idle CPU to look for this task. The lowest are used first, so that
// the others can sleep on.
static bool offer(struct task *t)
{
    for (unsigned w = 0; w < CPU_WORDS; w++)
        for (uint64_t bits = LOAD(&idle_map[w]) & (t->pinned ? t->affinity.word[w] : ~0UL); bits; bits &= bits - 1) {
            unsigned id = w * 64 + __builtin_ctzl(bits);
            if (!idle_clear(id))
                continue; // another sharer was faster
            if (!LOAD(&cpus[id].polling))
                cpu_kick(id);
            return true;
        }
    return false;
}

// Hand surplus work to one sleeping CPU. It repeats this as it leaves.
void wake_idle(void)
{
    uint64_t any = 0;
    for (unsigned w = 0; w < CPU_WORDS; w++)
        any |= LOAD(&idle_map[w]);
    for (unsigned i = 0; any && (i = look_next(i, task_end)) < task_end; i++) {
        struct task *t = processes[i];
        if (t && t->state == READY && !t->cpu && !halted_task(t) && !power_held(t) && offer(t))
            return;
    }
}

void cpu_offer(struct task *t)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST); // the task is READY before this looks
    offer(t);
}

// False if somebody took the bit to give this CPU a task.
bool cpu_idle_bit(struct cpu *c, bool on)
{
    if (!on)
        return idle_clear(c->id);
    STORE(&c->polling, 1);
    idle_set(c->id);
    return true;
}

// Fork, pipe and wait hand work over within microseconds, while waking a
// halted CPU of a virtual machine takes far longer. So watch for work before
// halting. Pending interrupts end the wait as well.
#define POLL_NS 200000
static bool poll_work(struct cpu *c, uint64_t start)
{
    do {
        for (unsigned i = 0; i < 256; i++) { // the clock is a shared device for QEMU
            if (irq_waiting() || !idle(c->id) || uring_noticed())
                return true;
        }
    } while (monotonic_ns() - start < POLL_NS || uring_watching());
    // wake_idle clears the bit before it reads polling. One side always sees
    // the other's store.
    STORE(&c->polling, 0);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return !idle(c->id);
}

// Without the lock or a share. True if someone offered work.
bool cpu_watch(struct cpu *c)
{
    uint64_t start = monotonic_ns();
    do {
        for (unsigned i = 0; i < 64; i++) {
            if (!idle(c->id))
                return true;
            cpu_relax();
            panic_stop();
        }
    } while (!irq_waiting() && !uring_watching() && monotonic_ns() - start < POLL_NS);
    return false;
}

// A kick sent after the unlock stays pending and ends WFI despite DAIF.I.
void cpu_idle_wait(void)
{
    struct cpu *c = this_cpu();
    uint64_t start = monotonic_ns();
    STORE(&c->polling, cpu_count > 1);
    idle_set(c->id);
    cpu_unlock();
    lockstat_key(c, 0, NULL);
    if (!c->polling || !poll_work(c, start))
        irq_wait();
    cpu_lock();
    STORE(&c->polling, 0);
    idle_clear(c->id);
    c->idle_ns += monotonic_ns() - start;
}

static uint64_t online(unsigned word)
{
    unsigned rest = cpu_count - word * 64;
    return rest < 64 ? (1UL << rest) - 1 : ~0UL;
}

// sched_setaffinity, sched_getaffinity and getcpu.
long affinity_call(struct task *t, uint64_t *a)
{
    struct space *s = &t->proc->mm->space;
    size_t size = CPU_WORDS * 8;
    if (a[8] == SYS_getcpu) {
        unsigned cpu = this_cpu()->id, node = 0;
        return (a[0] && copy_to_user(s, a[0], &cpu, sizeof cpu)) ||
               (a[1] && copy_to_user(s, a[1], &node, sizeof node)) ? -EFAULT : 0;
    }
    bool get = a[8] == SYS_sched_getaffinity;
    if (get && (a[1] < size || a[1] % 8))
        return -EINVAL;
    struct task *target = a[0] ? find_task(t, (unsigned)a[0]) : t;
    if (!target)
        return -ESRCH;
    if (get) {
        struct cpuset set = target->affinity;
        if (!target->pinned)
            for (unsigned w = 0; w < CPU_WORDS; w++)
                set.word[w] = online(w);
        return copy_to_user(s, a[2], &set, size) ? -EFAULT : (long)size;
    }
    struct cpuset set = {0};
    if (!a[1])
        return -EINVAL;
    if (copy_from_user(s, &set, a[2], a[1] < size ? a[1] : size))
        return -EFAULT;
    bool some = false, all = true;
    for (unsigned w = 0; w < CPU_WORDS; w++) {
        set.word[w] &= online(w);
        some |= set.word[w];
        all &= set.word[w] == online(w);
    }
    if (!some)
        return -EINVAL;
    if (t->euid != target->uid && t->euid != target->euid && !ns_capable(t, target->user, CAP_SYS_NICE))
        return -EPERM;
    target->pinned = !all;
    target->affinity = set;
    if (target->cpu && !cpu_allowed(target, target->cpu->id)) {
        if (target == t)
            task_ready(t); // the dispatcher picks another task
        else
            evict(target);
    }
    return 0;
}

// Returns to cpu_idle in vectors.S, which never uses this frame again.
void secondary_main(void)
{
    struct cpu *c = this_cpu();
    timer_cpu();
    STORE(&c->online, 1);
    cpu_lock();
}

// Memory of the other CPUs, once at boot.
void smp_prepare(void)
{
    static char first[STACK_PAGES * PAGE_SIZE] __attribute__((aligned(16)));
    unsigned present = gic_cpus();
    if (prepared)
        return;
    cpus[0].online = 1;
    cpus[0].stack = (uintptr_t)first + sizeof first;
    for (prepared = 1; prepared < present && prepared < MAX_CPUS; prepared++) {
        struct cpu *c = &cpus[prepared];
        uintptr_t stack = alloc_pages(STACK_PAGES);
        if (!stack || !cpu_prepare(c))
            break;
        c->id = prepared;
        c->open = true;
        c->stack = (uintptr_t)direct(stack) + STACK_PAGES * PAGE_SIZE;
        stash_setup(prepared);
    }
    if (prepared > 1)
        stash_setup(0);
}

void smp_start(void)
{
    extern char secondary_start[];
    static bool started;
    cpu_lock();
    if (started)
        return;
    started = true;
    for (unsigned i = 1; i < prepared; i++) {
        long err = cpu_on(i, physical(secondary_start), physical(&cpus[i]));
        uint64_t start = monotonic_ns();
        while (!err && !LOAD(&cpus[i].online))
            if (monotonic_ns() - start > LOCKUP_NS)
                err = -ETIMEDOUT;
        if (err) {
            klog(KERN_ERR, "CPU%u failed to start error=%ld", i, err);
            break;
        }
        cpu_count++;
    }
#ifndef CONFIG_KTEST // keep the first record for tests/musl/klog.c
    klog(KERN_INFO, "smp: %u CPUs online", cpu_count);
#endif
}
