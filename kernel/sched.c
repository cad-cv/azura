// run_tasks starts a process tree. exception_dispatch returns the next
// exception frame and user table root, with IRQs masked until eret. A null frame
// sends the CPU to idle_dispatch. Everything here runs under the kernel lock.
#include <kernel/sysno.h>
#include <kernel/net.h>
#include <kernel/driver.h>
#include <kernel/signal.h>
#include <kernel/boot.h>
#include <kernel/disk.h>
#include <kernel/smp.h>
#include <kernel/timer.h>
#include <kernel/uring.h>
#include <kernel/cgroup.h>
#include <kernel/share.h>

struct resume { struct frame *frame; uintptr_t root; };
#define current (this_cpu()->current)
static unsigned cursor;
static struct frame *continuation;
struct task *disk_owner;
static struct wait_queue contenders;

// Commit exec only after loading the replacement. Parent/child links
// and PID lookups keep the leader slot. The caller keeps its live stack.
struct task *exec_leader(struct task *t)
{
    struct task *head = t->proc->head;
    retire_peers(t);
    if (t != head) {
        unsigned slot = head->slot;
        task_slot(t->slot, NULL);
        memcpy(head, t, sizeof *head);
        head->slot = slot;
        head->tid = t->proc->pid;
        t->saved = NULL;
        t->stack = 0;
        t->cpu = NULL;
        current = head;
        cursor = slot;
        task_look(head);
    }
    return head;
}

static struct resume resume_task(struct task *t, uint64_t now)
{
    struct cpu *c = this_cpu();
    c->system_start = c->resumed = now;
    tick_resume();
    if (t == disk_owner)
        return (struct resume){continuation, 0}; // EL1, keep user tables detached
    c->root = t->proc->mm->space.root;
    if (c->root) {
        wake_idle();
        cpu_load(c->root);
        c->user = 1; // EL0 next, the vector drops the lock on the way
    }
    if (t->trace.step || t->trace.hardware || c->debug)
        debug_load(t);
    return (struct resume){t->saved, c->root};
}
static struct frame *caller;

static void thread_entry(void)
{
    current->thread();
    scheduler_trap();
    __builtin_unreachable();
}

static void charge_system(void)
{
    uint64_t now = monotonic_ns(), elapsed = now - this_cpu()->system_start;
    this_cpu()->system_start = now;
    current->system_ns += elapsed;
    current->proc->system_ns += elapsed;
    this_cpu()->system_ns += elapsed;
}

// Queue for the disk mutex. The holder wakes everyone when it is done.
void disk_wait(struct task *t)
{
    sleep_on(t, &contenders, 0);
}

static void disk_release(void)
{
    if (!disk_owner) {
        proc_cleanup();
        wake_all(&contenders);
    }
}

// The syscall already has exclusive access under the kernel lock.
// Extend it across a switch with a sleeping mutex. Enqueue atomically with
// the cache predicate, then publish ownership with IRQs enabled. A racing
// completion can make us READY even before the nested SVC.
bool disk_park(struct wait_queue *q)
{
    if (!current)
        return false;
    struct image *mm = current->proc->mm;
    sleep_on(current, q, 0);
    mm->busy = false; // retain the outer dispatch's pin, drop exclusion
    irq_enable();
    disk_owner = current;
    scheduler_trap();
    disk_owner = NULL;
    irq_disable();
    mm->busy = true;
    return true;
}

// Signal delivery can finish a sleeping syscall or tear down the group.
static void deliver(struct task *t)
{
    if (!t->saved || t->thread || t->vfork_wait || t == disk_owner)
        return;
    struct image *mm = mm_lock(t);
    signal_return(t);
    if (t->populate.hi && t->saved && !halted_task(t) && t->sleeping != PAGING &&
        (t->state == READY || t->state == RUNNING))
        fault_populate(t);
    mm_unlock(mm);
}

// Shutdown runs neither its caller nor init again.
bool power_held(struct task *t)
{
    return power_caller && t != disk_owner && (t->proc == power_caller || t->proc->pid == 1);
}

// Sleepers whose time has come run before the others.
uint64_t tasks_expire(uint64_t now)
{
    uint64_t next = UINT64_MAX;
    for (unsigned word = 0; word * 64 < task_end; word++)
        for (uint64_t bits = timed_map[word]; bits; bits &= bits - 1) {
            unsigned i = word * 64 + __builtin_ctzl(bits);
            struct task *t = processes[i];
            if (!t || t->state != WAITING || !t->wake) {
                timed_map[word] &= ~(bits & -bits);
            } else if (t->wake <= now) {
                cancel_wait(t);
                task_ready(t);
                cursor = i ? i - 1 : MAX_TASKS; // next starts behind the cursor
            } else if (t->wake < next)
                next = t->wake;
        }
    return next;
}

// Nothing is left to do for a sleeper until somebody calls task_look.
static bool dormant(struct task *t)
{
    return t->state != READY && !halted_task(t) && !(pending(t) & ~t->sigmask);
}

// Only the boot CPU may return to run_tasks, once every task is gone.
static bool finished(void)
{
    TASK_EACH(i)
        if (processes[i] && processes[i]->saved)
            return false;
    return !power_caller;
}

static bool networking;
static struct resume next(void)
{
    struct task *last = current;
    if (current) {
        if (current->wake)
            deadline_add(current->wake);
        if (current->state == RUNNING)
            current->state = current->wake ? WAITING : READY;
        if (processes[current->slot] == current) {
            task_look(current); // whatever it did to itself
            if (current->wake)
                task_timed(current);
        }
        current->cpu = NULL;
        current = NULL;
    }
    unsigned id = this_cpu()->id;
    if (net_pending) {
        networking = true;
        return (struct resume){net_schedule(), 0};
    }
    if (drivers_pending)
        disk_owner ? volume_rescue() : drivers_work();
    if (power_caller)
        power_poll();
    if (cgroup_quotas)
        cgroup_tick(monotonic_ns());
    if (disk_owner ? disk_owner == &uring_worker && uring_worker.state == READY : uring_due()) {
        current = &uring_worker;
        current->cpu = this_cpu();
        current->state = RUNNING;
        this_cpu()->system_start = monotonic_ns();
        return (struct resume){disk_owner ? continuation : uring_schedule(), 0};
    }
    uint64_t now = monotonic_ns();
    struct task *best = NULL;
    unsigned first = cursor < task_end ? cursor + 1 : task_end;
    // Go round once, from behind the last choice up to it.
    for (unsigned slot, from = first, to = task_end, lap = 0; lap < 2;) {
        if ((slot = look_next(from, to)) == to) {
            lap++;
            from = 0;
            to = first;
            continue;
        }
        from = slot + 1;
        struct task *t = processes[slot];
        if (!t) { // woken on its way out
            __atomic_fetch_and(&look_map[slot / 64], ~(1UL << slot % 64), __ATOMIC_RELAXED);
            continue;
        }
        if (power_held(t))
            continue;
        if (t->cpu) {
            // While its group is protected no signal can be delivered. Idle CPUs
            // would only steal the task from each other and starve the disk IRQ.
            // One that is about to start its call over comes here by itself.
            if (!held(t) && !disk_interrupted(t))
                task_overlook(t); // it comes here when it stops running
            if (!held(t) && (!disk_interrupted(t) || disk_protected(t) || t->sleeping == PAGING))
                continue;
            evict(t); // deliver signals and stops to remote threads here
        }
        if (t->state == WAITING && t->wake && t->wake <= now) {
            cancel_wait(t);
            task_ready(t);
        }
        deliver(t);
        if (processes[slot] != t)
            continue; // it is gone
        if (t->state == WAITING && t->wake)
            task_timed(t);
        if (dormant(t))
            task_overlook(t);
        if (halted_task(t) || t->state != READY || !cpu_allowed(t, id))
            continue;
        // Weights need a look at every task, equal ones just take turns.
        if (!sched_weighted) {
            best = t;
            break;
        }
        if (sched_better(t, best, last))
            best = t;
    }
    if (best) {
        // Delivering a signal to a later task may have ended or stopped it.
        if (!best->saved || best->state != READY || halted_task(best))
            return next();
        sched_picked(best);
        current = best;
        cursor = best->slot;
        task_overlook(best);
        best->cpu = this_cpu();
        best->state = RUNNING;
        return resume_task(best, now);
    }
    if (id || !finished())
        return (struct resume){0};
    return (struct resume){caller, 0};
}

// Runs on the CPU stack. The lock is free only inside cpu_idle_wait.
struct resume idle_dispatch(void)
{
    static const uint64_t none[32];
    for (;;) {
        collect_stack();
        share_settle();
        struct resume r = next();
        if (r.frame)
            return r;
        wake_idle(); // READY work may be pinned to a different idle CPU
        cpu_idle_wait();
        irq_dispatch(none);
    }
}

struct resume exception_dispatch(struct frame *f, unsigned kind)
{
    if (kind == 2 && networking) {
        networking = false;
        return next();
    }
    if (kind == 2 && current == &uring_worker && disk_owner != current) {
        current->state = WAITING; // one round of requests is done
        current->cpu = NULL;
        current = NULL;
        collect_stack();
        proc_cleanup();
        wake_all(&contenders);
        return next();
    }
    // IRQs in the park handoff may wake tasks, never replace the EL0 frame.
    if (kind == 1 && current && !current->thread && frame_kernel(f)) {
        irq_dispatch(f->x);
        return (struct resume){f, 0};
    }
    if (kind == 2 && current && current == disk_owner) {
        if (current->state == READY) {
            current->state = RUNNING;
            return (struct resume){f, 0};
        }
        charge_system();
        continuation = f;
        return next();
    }
    if (current && !current->thread) {
        cpu_charge_user(this_cpu(), current);
    }
    if (!this_cpu()->entered)
        this_cpu()->system_start = monotonic_ns();
    this_cpu()->entered = false;
    if (current)
        current->state = RUNNING; // another CPU may have left a stale wakeup
    collect_stack();
    share_settle();
    if (kind == 2) {
        if (!processes[0])
            panic_dump("unexpected scheduler call", f->x);
        if (!current)
            caller = f;
        else
            task_exit(current, 0);
    } else if (kind == 1) {
        bool tick = irq_dispatch(f->x);
        if (current && !current->saved)
            return next();
        if (!current)
            return (struct resume){f, 0};
        current->saved = f;
        current->ticks += tick;
    } else {
        uint64_t far, esr = frame_syndrome(f, &far);
        current->saved = f;
        if ((esr >> 26) == 0x15 && !(esr & 0xffff)) {
            enum trace_entry entry = RUN_CALL;
            if (current->trace.tracer || current->trace.phase || current->trace.seccomp) {
                struct image *mm = mm_lock(current);
                entry = trace_syscall(current);
                mm_unlock(mm);
                if (entry == LEAVE_CALL)
                    return next();
            }
            if (entry == RUN_CALL && disk_owner && disk_serialized(current)) {
                // No side effects yet. Use ordinary restart/EINTR handling.
                f->pc -= CALL_SIZE;
                // Exit and sigreturn must never expose EINTR to EL0.
                if (f->x[8] != SYS_exit && f->x[8] != SYS_exit_group && f->x[8] != SYS_rt_sigreturn)
                    current->sleeping = RETRY;
                else if (current->trace.phase == INSIDE)
                    current->trace.phase = ENTRY; // not started, so not finished either
                sleep_on(current, &contenders, 0);
                return next();
            }
            struct image *mm = mm_lock(current);
            current->trace.x0 = f->x[0];
            if (entry == RUN_CALL)
                run_syscall(current, f);
            if (!disk_owner && ext_orphans && current->state == RUNNING &&
                current->proc->mm == mm && !current->wake && !current->sleeping)
                ext_reap();
            mm_unlock(mm);
            charge_system();
            // Hand the disk over. A writer that sleeps in every call would
            // otherwise retake it each time and starve a waiting fsync.
            bool yield = !disk_owner && contenders.head;
            disk_release();
            if (!power_caller && !yield && !uring_due() && current->state == RUNNING && !current->wake &&
                !halted_task(current)) {
                deliver(current);
                if (current->state == RUNNING && !halted_task(current))
                    return resume_task(current, this_cpu()->system_start);
            }
        } else {
            struct image *mm = mm_lock(current);
            bool handled = signal_fault(current, esr, far);
            mm_unlock(mm);
            charge_system();
            disk_release();
            // A tracer hears of the signal before any handler runs.
            if (handled && current->state == RUNNING && !current->proc->mm->space.oom &&
                !(current->trace.tracer && pending(current)))
                return resume_task(current, this_cpu()->system_start);
            if (handled)
                return next();
            if (!legacy_visible())
                return next();
            print("[EL0] killed pc=");
            hex(f->pc);
            print(" far=");
            hex(far);
            decode(esr);
            print("\n");
        }
    }
    return next();
}

bool run_tasks(struct task *tasks, size_t n)
{
    vfs_init();
    if (!n || n > MAX_TASKS || processes[0])
        return false;
    size_t i;
    for (i = 0; i < n; i++) {
        struct task *t = &tasks[i];
        if (!!t->thread == !!t->image.space.root)
            break;
        if (!task_start(t, i, processes[0]))
            break;
        // Independently booted peers are separate jobs, not forks of init.
        if (i)
            t->proc->pgid = t->proc->pid;
        struct frame *f = t->saved;
        for (size_t j = 0; j < sizeof *f; j++)
            ((volatile unsigned char *)f)[j] = 0;
        if (t->thread)
            frame_enter_kernel(f, thread_entry, f, true);
        else
            frame_enter_user(f, t->proc->mm->entry, t->proc->mm->sp);
    }
    if (i == n) {
        uint64_t flags = irq_save();
        cursor = MAX_TASKS;
        size_t room = ram_size >> 17; // a task takes 60 KiB or so for itself
        task_limit = room < 128 ? 128 : room < MAX_TASKS ? room : MAX_TASKS;
        timer_setup();
        smp_start();
        scheduler_trap();
        collect_stack();
        irq_restore(flags);
    }
    tick_resume();
    // Back on the original stack with user tables detached.
    for (size_t j = 0; j < n; j++) {
        if (j < i && tasks[j].stack) {
            files_close(&tasks[j], false);
            free_pages(tasks[j].stack, TASK_PAGES);
        }
        if (tasks[j].proc) {
            pidfd_reaped(tasks[j].proc);
            drop_image(&tasks[j]);
            tasks[j].proc = NULL;
        }
        task_slot(j, NULL);
        space_free(&tasks[j].image.space);
    }
    images_free();
    places_free();
    return i == n;
}

// Serial watchdog request. IRQ masking keeps the slot snapshot stable.
void task_dump(void)
{
    static const char *states[] = {"ready", "running", "waiting", "zombie"};
    static const char *waits[] = {"none", "retry", "child", "fifo", "delay",
                                  "poll", "suspend", "sigwait", "futex", "ipc", "page"};
    print("[watchdog] task snapshot\n");
    cpu_dump();
    for (unsigned i = 0; i < task_end; i++) {
        struct task *t = processes[i];
        if (!t)
            continue;
        print("pid=");
        hex(t->tid);
        print(" ");
        print(states[t->state]);
        print(" wait=");
        print(t->vfork_wait ? "vfork" : waits[t->sleeping]);
        if (t->proc->stopped)
            print(" stopped");
        if (t->saved) {
            print(" pc=");
            hex(t->saved->pc);
            print(" x8=");
            hex(t->saved->x[8]);
        }
        print("\n");
    }
}
