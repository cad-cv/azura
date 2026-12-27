// Nice values, scheduling policies and the weighted choice of the next task.
// While every task has the default weight the scheduler stays a plain rotation
// and never calls sched_better.
#include <kernel/sysno.h>
#include <kernel/timer.h>
#include <kernel/smp.h>
#include <kernel/disk.h>
#include <kernel/cgroup.h>

enum { OTHER, FIFO_RT, RR_RT, BATCH, IDLE = 5 };
#define RESET_ON_FORK 0x40000000
#define SLICE 10000000UL // one tick

bool sched_weighted;
static uint64_t floor_vruntime;

// Linux's table: each step changes the share of a CPU by about ten percent.
unsigned sched_weight(struct task *t)
{
    static const unsigned weights[40] = {
        88761, 71755, 56483, 46273, 36291, 29154, 23254, 18705, 14949, 11916,
        9548, 7620, 6100, 4904, 3906, 3121, 2501, 1991, 1586, 1277,
        1024, 820, 655, 526, 423, 335, 272, 215, 172, 137,
        110, 87, 70, 56, 45, 36, 29, 23, 18, 15};
    unsigned own = t->policy == IDLE ? 3 : weights[t->nice + 20];
    return cgroup_weights ? cgroup_share(t, own) : own;
}

static bool realtime(struct task *t)
{
    return t->policy == FIFO_RT || t->policy == RR_RT;
}

static void changed(struct task *t)
{
    if (realtime(t) || sched_weight(t) != 1024)
        sched_weighted = true;
}

void sched_inherit(struct task *t, struct task *parent)
{
    t->nice = parent ? parent->nice : 0;
    t->policy = parent ? parent->policy : OTHER;
    t->rt_priority = parent ? parent->rt_priority : 0;
    if (parent && parent->reset_on_fork) {
        if (realtime(t))
            t->policy = OTHER;
        t->rt_priority = 0;
        if (t->nice < 0)
            t->nice = 0;
    }
    t->reset_on_fork = false;
    t->vruntime = floor_vruntime;
    t->charged = 0;
    changed(t);
}

// Fold the time since the last choice into the weighted run time. A task that
// slept, or ran while nobody was weighted, starts close to the others.
static void account(struct task *t)
{
    uint64_t total = t->user_ns + t->system_ns;
    t->vruntime += (total - t->charged) * 1024 / sched_weight(t);
    t->charged = total;
    if (t->vruntime + 2 * SLICE < floor_vruntime)
        t->vruntime = floor_vruntime - 2 * SLICE;
}

// Without weights only keep the bookkeeping neutral.
void sched_picked(struct task *t)
{
    if (!sched_weighted) {
        t->charged = t->user_ns + t->system_ns;
        t->vruntime = floor_vruntime;
    } else if (!realtime(t) && t != disk_owner && t->vruntime > floor_vruntime)
        floor_vruntime = t->vruntime;
}

// A task parked inside the kernel holds the disk, so it always goes first.
// Ties keep the rotation, except that a FIFO task keeps the CPU it had.
bool sched_better(struct task *t, struct task *best, struct task *last)
{
    account(t);
    if (!best || t == disk_owner)
        return true;
    if (best == disk_owner)
        return false;
    int a = realtime(t) ? t->rt_priority : 0, b = realtime(best) ? best->rt_priority : 0;
    if (a != b)
        return a > b;
    if (a)
        return t == last && t->policy == FIFO_RT;
    return t->vruntime < best->vruntime;
}

// Now and then: back to plain turns once no weight is left.
void sched_review(void)
{
    if (!sched_weighted)
        return;
    TASK_EACH(i) {
        struct task *t = processes[i];
        if (t && t->saved && (realtime(t) || sched_weight(t) != 1024))
            return;
    }
    sched_weighted = false;
}

void sched_yield_call(struct task *t)
{
    task_ready(t);
    t->vruntime += SLICE * 1024 / sched_weight(t);
}

static bool may_change(struct task *t, struct task *target)
{
    return ns_capable(t, target->user, CAP_SYS_NICE) || t->euid == target->euid || t->euid == target->uid;
}

long nice_call(struct task *t, uint64_t *a)
{
    unsigned which = a[0], who = a[1];
    int value = a[2], found = 0, err = 0;
    if (which > 2)
        return -EINVAL;
    if (value < -20)
        value = -20;
    if (value > 19)
        value = 19;
    if (who && !(who = which < 2 ? pid_in(t, who) : uid_in(t, who)))
        return -ESRCH;
    if (!who)
        who = which == 0 ? t->tid : which == 1 ? t->proc->pgid : t->uid;
    for (unsigned i = 0; i < task_end; i++) {
        struct task *w = processes[i];
        if (!w || !w->proc->refs || (!w->saved && which) ||
            (which == 0 ? w->tid : which == 1 ? w->proc->pgid : w->uid) != who)
            continue;
        if (a[8] == SYS_getpriority) {
            found = 20 - w->nice > found ? 20 - w->nice : found;
            continue;
        }
        found = 1;
        if (!may_change(t, w))
            err = -EPERM;
        else if (value < w->nice && !capable(t, CAP_SYS_NICE))
            err = -EACCES;
        else {
            w->nice = value;
            changed(w);
        }
    }
    return !found ? -ESRCH : a[8] == SYS_getpriority ? found : err;
}

struct sched_attr {
    unsigned size, policy;
    uint64_t flags;
    int nice;
    unsigned priority;
    uint64_t runtime, deadline, period;
};

static long set_policy(struct task *t, struct task *w, int policy, int priority, int nice, bool reset)
{
    bool rt = policy == FIFO_RT || policy == RR_RT;
    if ((policy != OTHER && policy != BATCH && policy != IDLE && !rt) ||
        priority < 0 || priority > 99 || rt != (priority > 0))
        return -EINVAL;
    if (!capable(t, CAP_SYS_NICE)) {
        bool drop = policy == w->policy || w->policy != IDLE;
        if (!may_change(t, w) || (rt && (policy != w->policy || priority > w->rt_priority)) ||
            !drop || nice < w->nice || (w->reset_on_fork && !reset))
            return -EPERM;
    }
    w->policy = policy;
    w->rt_priority = priority;
    if (!rt)
        w->nice = nice;
    w->reset_on_fork = reset;
    changed(w);
    return 0;
}

static long attributes(struct task *t, struct task *w, uint64_t *a)
{
    struct space *s = &t->proc->mm->space;
    struct sched_attr attr = {0};
    if (a[8] == SYS_sched_getattr) {
        unsigned size = a[2];
        if (!a[1] || a[3] || size < sizeof attr || size > PAGE_SIZE)
            return -EINVAL;
        attr = (struct sched_attr){.size = sizeof attr, .policy = w->policy,
            .flags = w->reset_on_fork, .nice = realtime(w) ? 0 : w->nice,
            .priority = w->rt_priority, .runtime = realtime(w) ? 0 : SLICE};
        return copy_to_user(s, a[1], &attr, sizeof attr);
    }
    if (!a[1] || a[2])
        return -EINVAL;
    if (copy_from_user(s, &attr.size, a[1], 4))
        return -EFAULT;
    if (attr.size && attr.size < sizeof attr)
        return -E2BIG;
    if (copy_from_user(s, &attr, a[1], sizeof attr))
        return -EFAULT;
    if ((attr.flags & ~1UL) || attr.nice < -20 || attr.nice > 19)
        return -EINVAL;
    return set_policy(t, w, attr.policy, attr.priority, attr.nice, attr.flags & 1);
}

long sched_call(struct task *t, uint64_t *a)
{
    struct space *s = &t->proc->mm->space;
    if (a[8] == SYS_sched_get_priority_max || a[8] == SYS_sched_get_priority_min) {
        if (a[0] == FIFO_RT || a[0] == RR_RT)
            return a[8] == SYS_sched_get_priority_max ? 99 : 1;
        return a[0] == OTHER || a[0] == BATCH || a[0] == IDLE || a[0] == 6 ? 0 : -EINVAL;
    }
    if ((int)a[0] < 0)
        return -EINVAL;
    struct task *w = (int)a[0] ? find_task(t, a[0]) : t;
    if (!w || !w->proc->refs || !w->saved)
        return -ESRCH;
    int value = 0;
    switch (a[8]) {
    case SYS_sched_setparam: case SYS_sched_setscheduler: {
        uintptr_t from = a[a[8] == SYS_sched_setscheduler ? 2 : 1];
        if (!from)
            return -EINVAL;
        if (copy_from_user(s, &value, from, sizeof value))
            return -EFAULT;
        int policy = a[8] == SYS_sched_setscheduler ? (int)a[1] : w->policy;
        if (policy < 0)
            return -EINVAL;
        bool reset = a[8] == SYS_sched_setscheduler ? policy & RESET_ON_FORK : w->reset_on_fork;
        return set_policy(t, w, policy & ~RESET_ON_FORK, value, w->nice, reset);
    }
    case SYS_sched_getscheduler: return w->policy | (w->reset_on_fork ? RESET_ON_FORK : 0);
    case SYS_sched_getparam:
        if (!a[1])
            return -EINVAL;
        return copy_to_user(s, a[1], &w->rt_priority, sizeof value);
    case SYS_sched_rr_get_interval: {
        struct timespec ts = {0, w->policy == FIFO_RT ? 0 : SLICE};
        return copy_to_user(s, a[1], &ts, sizeof ts);
    }
    default: return attributes(t, w, a);
    }
}
