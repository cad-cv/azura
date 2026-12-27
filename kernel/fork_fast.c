// clone of a process with one thread, and vfork, under a share of the kernel
// lock. clone_shared leaves everything rare to clone_task in kernel/process.c.
#include <kernel/clone.h>
#include <kernel/cgroup.h>
#include <kernel/fast.h>
#include <kernel/ref.h>
#include <kernel/tasks.h>
#include <kernel/swap.h>
#include <kernel/timer.h>
#include <kernel/uffd.h>

#define THREAD_KNOWN                                                                                   \
    (CLONE_THREAD_SHARED | CLONE_SYSVSEM | CLONE_SETTLS | CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID | \
     CLONE_DETACHED | CLONE_CHILD_SETTID)
#define KNOWN                                                                                             \
    (CLONE_VM | CLONE_VFORK | CLONE_SYSVSEM | CLONE_SETTLS | CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID | \
     CLONE_DETACHED | CLONE_CHILD_SETTID)

// Limits, namespaces, weights and userfaults all need a closer look.
static bool ordinary(struct task *p, uint64_t flags, uintptr_t stack)
{
    struct process *q = p->proc;
    bool fits = flags & CLONE_THREAD
                    ? !(flags & ~THREAD_KNOWN) && (flags & CLONE_THREAD_SHARED) == CLONE_THREAD_SHARED && stack
                    : !(flags & ~KNOWN) && !(flags & CLONE_VM) == !(flags & CLONE_VFORK) && q->refs == 1;
    return fits && stack < USER_TOP &&
           !(stack & (STACK_ALIGN - 1)) && (!p->uid || q->nproc_limit == UNLIMITED) && p->user == &init_userns &&
           p->ns == &init_nsset && pidns_of(p) == &init_pidns && cgroup_of(p) == &root_cgroup &&
           root_cgroup.tasks < root_cgroup.pids_max && !cgroup_bounded && !sched_weighted && !uffd_used && !swap_active;
}

// A copy of the caller's memory, with the number of the child where it asked.
static bool memory(struct task *p, struct image **out, uint64_t flags, uint64_t *a, unsigned tid)
{
    struct image *from = p->proc->mm, *mm;
    struct space *s = &from->space;
    if (flags & CLONE_VM) {
        ref_get(&from->users);
        *out = from;
        return true;
    }
    if (!(mm = new_image(*from)))
        return false;
    mm->space.root = 0;
    mm->lock_future = 0;
    mm->mdwe = mdwe_inherit(from);
    space_lock(s);
    unsigned word;
    bool ok = (!(flags & CLONE_PARENT_SETTID) || user_fast(s, a[2], &tid, sizeof tid, true)) &&
              (!(flags & CLONE_CHILD_SETTID) || user_fast(s, a[4], &word, sizeof word, false)) &&
              space_copy(&mm->space, s);
    space_unlock(s);
    if (!ok) {
        lose_image(mm);
        return false;
    }
    if (flags & CLONE_CHILD_SETTID) { // present in the parent, so at worst it takes a copy
        space_lock(&mm->space);
        ok = !copy_to_user(&mm->space, a[4], &tid, sizeof tid);
        space_unlock(&mm->space);
        p->cold = 0;
        if (!ok) {
            put_image(mm);
            return false;
        }
    }
    *out = mm;
    return true;
}

// Nobody finds the child before task_publish, except by its slot, which is
// taken first. What goes wrong up to there costs a number but nothing else.
enum share clone_shared(struct task *p, struct frame *f)
{
    uint64_t *a = f->x, flags = (unsigned)a[0] & ~0xffu, signal = a[0] & 0xff;
    if (signal > 64 || !ordinary(p, flags, a[1]) ||
        ((flags & CLONE_VFORK) && (flags & (CLONE_PARENT_SETTID | CLONE_CHILD_SETTID))))
        return SHARE_LEAVE;
    if (flags & CLONE_THREAD)
        return signal ? SHARE_LEAVE : thread_start(p, f);
    unsigned tid;
    tasks_enter();
    unsigned slot = task_reserve(&tid);
    tasks_leave();
    if (!slot)
        return SHARE_LEAVE;
    struct image *mm = NULL;
    struct task *t = slot_ready(slot) ? slot_task(slot) : NULL;
    if (t && memory(p, &mm, flags, a, tid)) {
        slot_process(slot)->mm = mm;
        if (task_prepare(t, slot, p))
            goto ready;
        put_image(mm);
    }
    tasks_enter();
    task_unreserve(slot);
    tasks_leave();
    return SHARE_LEAVE;

ready:
    t->tid = t->proc->pid = tid;
    t->sigmask = p->sigmask;
    t->proc->exit_signal = signal;
    t->proc->personality = p->proc->personality;
    frame_copy(t->saved, f);
    t->saved->psr &= ~SINGLE_STEP;
    t->saved->x[0] = 0;
    if (a[1])
        t->saved->usp = a[1];
    if (flags & CLONE_SETTLS)
        t->saved->tls = a[3];
    if (flags & CLONE_CHILD_CLEARTID)
        t->clear_tid = a[4];
    a[0] = tid;
    p->sleeping = NONE;
    if (!(flags & CLONE_VFORK)) {
        tasks_enter();
        task_publish(t, slot, p, READY);
        tasks_leave();
        cpu_offer(t); // it may be gone already, but its slot is not
        return SHARE_DONE;
    }
    // The child takes over this CPU, unless something else has to happen first.
    struct cpu *c = this_cpu();
    bool here = share_fit(c, t);
    t->proc->lender = p;
    p->saved = f;
    p->vfork_wait = true;
    share_charge(c, p);
    p->state = WAITING;
    p->cpu = NULL;
    tasks_enter();
    task_publish(t, slot, p, here ? RUNNING : READY);
    tasks_leave();
    if (here)
        task_overlook(t);
    else
        cpu_offer(t);
    return share_switch(here ? t : NULL, !here);
}
