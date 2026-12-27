// Running out of memory. frame_alloc serves user pages and keeps a reserve
// for the kernel, memory_short makes room or kills the largest process, and
// memory_committed totals what processes could still ask for.
#include <kernel/disk.h>
#include <kernel/signal.h>
#include <kernel/boot.h>
#include <kernel/smp.h>
#include <kernel/cgroup.h>
#include <kernel/swap.h>
#include <kernel/timer.h>

#define RESERVE 256 // pages user memory cannot take
#define RETRY_NS 5000000UL

bool frame_spare(void)
{
    while (!pages_plenty(RESERVE))
        if (!cpu_exclusive() || !cache_reclaim())
            return false;
    return true;
}

uintptr_t frame_alloc(void)
{
    if (cgroup_bounded) {
        struct task *t = this_cpu()->current;
        if (cgroup_full(t, 1))
            return 0;
        cgroup_spend(t, 1);
    }
    return frame_spare() ? alloc_pages(1) : 0;
}

static size_t resident(uintptr_t root, size_t *total)
{
    size_t rss = 0;
    *total = 0;
    for (struct region *r = *regions_of(root); r; r = r->next)
        if (r->root == root) {
            rss += user_resident(root, r->start, r->end).total;
            *total += (r->end - r->start) / PAGE_SIZE;
        }
    return rss;
}

static int pause_task(struct task *t)
{
    t->wake = monotonic_ns() + RETRY_NS;
    deadline_add(t->wake);
    t->state = WAITING;
    return FAULT_BLOCKED;
}

// Processes that share all their memory after fork tie, the youngest loses.
// A group that is full chooses among its own.
static struct task *victim(size_t *most, struct cgroup *full)
{
    struct task *worst = NULL;
    *most = 0;
    for (unsigned i = 0; i < task_end; i++) {
        struct task *t = processes[i];
        if (!t || t != t->proc->head || !t->proc->refs || t->proc->pid == 1 || t->proc->oom_adjust == -1000 ||
            (full && !cgroup_inside(cgroup_of(t), full)))
            continue;
        size_t total, rss = resident(t->proc->mm->space.root, &total);
        if (rss && (!worst || rss > *most || (rss == *most && t->proc->pid > worst->proc->pid))) {
            worst = t;
            *most = rss;
        }
    }
    return worst;
}

// Called with nothing held, after a fault found no frame. Returns 0 to try
// again at once, or FAULT_BLOCKED with t asleep or about to die.
int memory_short(struct task *t)
{
    struct cgroup *full = cgroup_bounded ? cgroup_full(t, 1) : NULL;
    if (!full && region_unpin(RESERVE))
        return 0;
    if (!full && (cache_clean(t) || swap_wait(t)))
        return FAULT_BLOCKED;
    // One victim at a time. Its memory returns as soon as it can exit.
    for (unsigned i = 0; i < task_end; i++) {
        struct task *p = processes[i];
        if (p && p->proc->refs && p->proc->pid != 1 && (!full || cgroup_inside(cgroup_of(p), full)) &&
            (p->proc->pending & BIT_SIG(9)))
            return pause_task(t);
    }
    size_t rss, total;
    struct task *p = victim(&rss, full);
    if (!p || t->proc == p->proc) {
        // Only the caller's process can give memory back.
        p = t;
        rss = resident(t->proc->mm->space.root, &total);
        t->proc->mm->space.oom = true;
        TASK_EACH(i)
            if (processes[i] && processes[i]->proc->mm == t->proc->mm)
                task_look(processes[i]);
    } else {
        resident(p->proc->mm->space.root, &total);
        signal_send(p, (struct siginfo){.signo = 9, .code = 128});
    }
    if (full) {
        full->max_hits++;
        for (struct cgroup *g = cgroup_of(p); g->parent; g = g->parent)
            g->oom_kill++;
        if (full->oom_group)
            cgroup_kill(full);
        cgroup_changed(full, "memory.events");
    }
    klog(KERN_ERR, "%sOut of memory: Killed process %u (%s) total-vm:%lukB, rss:%lukB", full ? "Memory cgroup: " : "",
         p->proc->pid, p->comm, total * 4, rss * 4);
    return p == t ? FAULT_BLOCKED : pause_task(t);
}

// Pages that private writable and shared memory may still turn into.
size_t memory_committed(void)
{
    size_t pages = 0;
    for (struct layout *l = NULL; (l = layout_next(l));)
        for (struct region *r = l->regions; r; r = r->next)
            if (!(r->flags & (R_NORESERVE | R_SHARED)) && (r->prot & 2))
                pages += (r->end - r->start) / PAGE_SIZE;
    return pages + cached_pages;
}
