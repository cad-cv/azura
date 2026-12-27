// share_enter runs a page fault, a system call or a mere kick next to those of
// other CPUs.
#include <kernel/sysno.h>
#include <kernel/boot.h>
#include <kernel/disk.h>
#include <kernel/fast.h>
#include <kernel/share.h>
#include <kernel/smp.h>
#include <kernel/spin.h>
#include <kernel/tasks.h>

#define ROOM 256
#define TRIES 4
static struct { unsigned count; struct { void (*run)(void *); void *arg; } work[ROOM]; } later[MAX_CPUS];
static bool settle;

// share_enter leaves room for ROOM / 2 calls. Queue a list, not its members.
void share_later(void (*run)(void *), void *arg)
{
    unsigned id = this_cpu()->id, n = later[id].count;
    if (cpu_exclusive()) {
        run(arg);
        return;
    }
    if (n == ROOM)
        panic("too much work left by sharers");
    later[id].work[n].run = run;
    later[id].work[n].arg = arg;
    later[id].count = n + 1;
    if (!__atomic_load_n(&settle, __ATOMIC_RELAXED))
        __atomic_store_n(&settle, true, __ATOMIC_RELAXED);
}

// Taking the lock ordered all of this after the shares it came from.
void share_settle(void)
{
    // The parked holder of the disk may use names that this would free.
    if (!settle || disk_owner)
        return;
    settle = false;
    for (unsigned i = 0; i < cpu_count; i++) {
        for (unsigned n = 0; n < later[i].count; n++)
            later[i].work[n].run(later[i].work[n].arg);
        later[i].count = 0;
    }
}

// A wait4 that slept starts over, for all others sleeping is NONE. After a fault
// or a kick the frame of a sleeper needs the full way back, see trap_rewound.
static bool calm(struct task *t, share_call *call)
{
    return (t->sleeping == NONE || (t->sleeping == CHILD && call == wait_shared)) && fast_plain(t, SYS_wait4) &&
           !t->thread && !t->vfork_wait && !t->temporary && !t->wake && !t->populate.hi && !t->proc->mm->space.oom;
}

bool share_calm(struct task *t)
{
    return calm(t, NULL);
}

static share_call *const calls[512] = {
    [SYS_unlinkat] = unlink_shared,
    [SYS_openat] = open_shared,
    [SYS_close] = close_shared,
    [SYS_write] = write_shared,
    [SYS_pwrite64] = write_shared,
    [SYS_exit] = exit_shared,
    [SYS_exit_group] = exit_shared,
    [SYS_futex] = futex_shared,
    [SYS_brk] = share_break,
    [SYS_munmap] = share_edit,
    [SYS_clone] = clone_shared,
    [SYS_execve] = exec_shared,
    [SYS_mmap] = share_map,
    [SYS_mprotect] = share_edit,
    [SYS_madvise] = share_advise,
    [SYS_wait4] = wait_shared,
};

static share_call *handler(struct cpu *c, struct frame *f)
{
    unsigned class = c->esr >> 26 & 63;
    if (class == 0x15)
        return c->esr & 0xffff || f->x[8] >= 512 ? NULL : calls[f->x[8]];
    return class == 0x20 || class == 0x24 ? fault_shared : NULL;
}

// On the CPU stack with user clear, so evict may have taken the task.
unsigned share_enter(struct cpu *c, struct frame *f, uint64_t kind)
{
    share_call *call = kind ? NULL : handler(c, f);
    if ((!call && !(kind && irq_kicked())) || later[c->id].count > ROOM / 2)
        return ENTER_LOCKED;
    for (unsigned i = 0; i < TRIES; i++) {
        if (!cpu_share_wait(c))
            continue;
        struct task *t = c->current;
        unsigned slot = t ? t->slot : 0;
        enum share how = !t || !calm(t, call) ? SHARE_LEAVE : call ? call(t, f) : SHARE_DONE;
        spin_none("a call kept a spin lock");
        if (how == SHARE_SWITCH)
            return share_go(c, slot);
        if (how == SHARE_RELOAD) {
            cpu_attach(c, t->proc->mm->space.root);
            c->fast_ns += monotonic_ns() - c->left;
            return ENTER_SWITCHED;
        }
        bool done = how == SHARE_DONE;
        if (done) {
            cpu_attach(c, c->root);
            user_attach(c->root);
            if (call)
                c->fast_ns += monotonic_ns() - c->left;
        }
        cpu_unshare(c);
        return done ? ENTER_DONE : ENTER_LOCKED;
    }
    return ENTER_LOCKED;
}
