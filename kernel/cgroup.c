// Control groups: the tree, membership, task limits, CPU and memory accounts.
// Nothing is counted per page or per switch. cgroup_usage and cgroup_memory add
// up the processes of a group when somebody asks or a limit is near.
#include <kernel/timer.h>
#include <kernel/cgroup.h>
#include <kernel/mm.h>
#include <kernel/notify.h>
#include <kernel/signal.h>
#include <kernel/smp.h>

struct cgroup root_cgroup = {.id = 1, .pids_max = UNLIMITED, .memory_max = UNLIMITED,
                             .memory_high = UNLIMITED, .weight = 100, .quota = UNLIMITED, .period = PERIOD_NS};
unsigned cgroup_limits, cgroup_quotas, cgroup_weights, cgroup_bounded;

bool cgroup_inside(struct cgroup *g, struct cgroup *top)
{
    while (g && g != top)
        g = g->parent;
    return g;
}

// Tell inotify watchers and pollers that an events file changed.
void cgroup_changed(struct cgroup *g, const char *file)
{
    for (struct dentry *d = g->dir ? g->dir->children : NULL; d; d = d->next)
        if (same(d->name, file)) {
            notify(d, N_MODIFY);
            return;
        }
}

static void shift(struct cgroup *g, int processes, int tasks)
{
    for (; g; g = g->parent) {
        bool before = g->processes;
        g->processes += processes;
        g->tasks += tasks;
        if (g->tasks > g->pids_peak)
            g->pids_peak = g->tasks;
        if (g != &root_cgroup && before != !!g->processes)
            cgroup_changed(g, "cgroup.events");
    }
}

int cgroup_admit(struct task *t, struct cgroup *g)
{
    (void)t;
    for (; g; g = g->parent)
        if (g->tasks >= g->pids_max) {
            g->pids_hits++;
            cgroup_changed(g, "pids.events");
            return -EAGAIN;
        }
    return 0;
}

void cgroup_join(struct task *t, struct cgroup *g)
{
    struct process *p = t->proc;
    p->cgroup = g;
    p->cgroup_user = p->user_ns;
    p->cgroup_system = p->system_ns;
    shift(g, 1, p->refs);
}

// What the process used stays with the group and those above it.
void cgroup_leave(struct process *p)
{
    struct cgroup *g = p->cgroup;
    if (!g)
        return;
    for (struct cgroup *up = g; up; up = up->parent) {
        up->user_ns += p->user_ns - p->cgroup_user;
        up->system_ns += p->system_ns - p->cgroup_system;
    }
    shift(g, -1, -(int)p->refs);
    p->cgroup = NULL;
}

void cgroup_count(struct process *p, int tasks)
{
    if (p->cgroup)
        shift(p->cgroup, 0, tasks);
}

void cgroup_usage(struct cgroup *g, uint64_t *user, uint64_t *system)
{
    *user = g->user_ns;
    *system = g->system_ns;
    for (unsigned i = 0; i < task_end; i++) {
        struct task *t = processes[i];
        if (!t || t != t->proc->head || !t->proc->cgroup || !cgroup_inside(t->proc->cgroup, g))
            continue;
        *user += t->proc->user_ns - t->proc->cgroup_user;
        *system += t->proc->system_ns - t->proc->cgroup_system;
    }
}

// Mapped pages, shared ones divided between those that map them.
size_t cgroup_memory(struct cgroup *g)
{
    size_t bytes = 0;
    for (unsigned i = 0; i < task_end; i++) {
        struct task *t = processes[i];
        if (!t || t != t->proc->head || !t->proc->refs || !t->proc->mm || !cgroup_inside(cgroup_of(t), g))
            continue;
        uintptr_t root = t->proc->mm->space.root;
        bool seen = !root; // vfork shares the whole space
        for (unsigned j = 0; j < i && !seen; j++)
            seen = processes[j] && processes[j]->proc->mm == t->proc->mm && processes[j]->proc != t->proc &&
                   processes[j]->proc->refs;
        if (seen)
            continue;
        for (struct region *r = *regions_of(root); r; r = r->next)
            if (r->root == root)
                bytes += user_resident(root, r->start, r->end).pss;
    }
    size_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    if (pages > g->memory_peak)
        g->memory_peak = pages;
    return pages;
}

// The first group above t that has no page left. budget is what the last
// measurement left, so a group far from its limit is not measured again.
struct cgroup *cgroup_full(struct task *t, unsigned pages)
{
    if (!t || !t->proc || (t->proc->pending & BIT_SIG(9)))
        return NULL; // on its way out
    for (struct cgroup *g = cgroup_of(t); g; g = g->parent) {
        if (g->memory_max == UNLIMITED || g->budget >= (long)pages)
            continue;
        size_t used = cgroup_memory(g);
        g->budget = used < g->memory_max ? (long)(g->memory_max - used) : 0;
        if (g->budget < (long)pages)
            return g;
    }
    return NULL;
}

void cgroup_spend(struct task *t, unsigned pages)
{
    for (struct cgroup *g = t && t->proc ? cgroup_of(t) : NULL; g; g = g->parent)
        if (g->memory_max != UNLIMITED)
            g->budget -= pages;
}

bool cgroup_halted(struct task *t)
{
    if (!t->proc->cgroup || (t->proc->pending & BIT_SIG(9)))
        return false;
    for (struct cgroup *g = t->proc->cgroup; g; g = g->parent)
        if (g->frozen || g->throttled)
            return true;
    return false;
}

static struct cgroup *next_group(struct cgroup *g, struct cgroup *top)
{
    if (g->children)
        return g->children;
    while (g != top && !g->sibling)
        g = g->parent;
    return g == top ? NULL : g->sibling;
}

// Before the scheduler chooses. A period that used too much shortens the next.
static uint64_t release_at = UINT64_MAX; // when the first throttled group may go on
void cgroup_tick(uint64_t now)
{
    static uint64_t last;
    if (now - last < 1000000 && now < release_at)
        return;
    last = now;
    release_at = UINT64_MAX;
    for (struct cgroup *g = &root_cgroup; g; g = next_group(g, &root_cgroup)) {
        if (g->quota == UNLIMITED)
            continue;
        uint64_t user, system;
        cgroup_usage(g, &user, &system);
        uint64_t total = user + system;
        if (now - g->window >= g->period) {
            if (g->throttled)
                g->throttled_ns += now - g->since;
            g->throttled = false;
            uint64_t whole = (now - g->window) / g->period;
            uint64_t due = whole > 1000 ? UINT64_MAX : whole * g->quota;
            g->window = whole > 1000 ? now : g->window + whole * g->period;
            g->spent = total - g->spent > due ? g->spent + due : total;
            g->periods += g->processes != 0;
        }
        if (!g->throttled && total - g->spent >= g->quota) {
            g->throttled = true;
            task_look_all();
            g->throttles++;
            g->since = now;
        }
        if (g->throttled && g->window + g->period < release_at)
            release_at = g->window + g->period;
    }
    if (release_at != UINT64_MAX)
        deadline_add(release_at);
}

// Idle CPUs have no tick that would notice.
uint64_t cgroup_next(void)
{
    return release_at;
}

// The weight of a task, scaled by its groups. 100 leaves it as it is.
unsigned cgroup_share(struct task *t, unsigned weight)
{
    uint64_t w = weight;
    for (struct cgroup *g = t->proc->cgroup; g && g != &root_cgroup; g = g->parent)
        w = w * g->weight / 100;
    return w < 1 ? 1 : w > 10000000 ? 10000000 : w;
}

void cgroup_freeze(struct cgroup *g, bool on)
{
    if (g->frozen == on)
        return;
    g->frozen = on;
    cgroup_limits += on ? 1 : -1;
    task_look_all();
    for (struct cgroup *c = g; c; c = next_group(c, g))
        cgroup_changed(c, "cgroup.events");
}

void cgroup_kill(struct cgroup *g)
{
    for (unsigned i = 0; i < task_end; i++) {
        struct task *t = processes[i];
        if (t && t == t->proc->head && t->proc->refs && t->proc->cgroup && cgroup_inside(t->proc->cgroup, g))
            signal_send(t, (struct siginfo){.signo = 9, .code = 128});
    }
}

// The path below root, going up first if g is elsewhere.
int cgroup_path(struct cgroup *g, struct cgroup *root, char *out)
{
    unsigned n = 0;
    struct cgroup *base = root;
    for (; !cgroup_inside(g, base); base = base->parent) {
        memcpy(out + n, "/..", 3);
        n += 3;
    }
    unsigned len = 0;
    for (struct cgroup *c = g; c != base; c = c->parent)
        len += length(c->dir->name) + 1;
    if (n + len >= PATHLEN)
        return -ENAMETOOLONG;
    out[n + len] = 0;
    if (!(n + len))
        memcpy(out, "/", 2);
    for (struct cgroup *c = g; c != base; c = c->parent) {
        unsigned size = length(c->dir->name);
        len -= size + 1;
        out[n + len] = '/';
        memcpy(out + n + len + 1, c->dir->name, size);
    }
    return n;
}

// Processes live in leaves only, except in the first group.
static int may_hold(struct cgroup *g)
{
    return g->removed ? -ENODEV : g != &root_cgroup && g->control ? -EBUSY : 0;
}

int cgroup_move(struct task *caller, struct cgroup *to, unsigned pid)
{
    struct task *t = pid ? find_task(caller, pid) : caller;
    if (!t || !t->proc->refs || !t->proc->cgroup)
        return -ESRCH;
    struct cgroup *from = t->proc->cgroup, *common = from;
    int err = may_hold(to);
    if (err || from == to)
        return err;
    while (!cgroup_inside(to, common))
        common = common->parent;
    struct dentry *d = common->dir->children;
    while (d && !same(d->name, "cgroup.procs"))
        d = d->next;
    if (!d || !fs_access(caller, d->node, 2))
        return -EACCES;
    cgroup_leave(t->proc);
    cgroup_join(t, to);
    if (cgroup_weights)
        sched_weighted = true;
    return 0;
}

struct cgroup *cgroup_fd(struct task *t, int fd, int *err)
{
    struct file *f = getfile(t, fd);
    struct cgroup *g =
        f && f->entry && f->entry->node->sb->kind == CGROUPFS && TYPE(f->entry) == DIR ? cgroup_node(f->entry) : NULL;
    *err = !f ? -EBADF : !g ? -EBADF : may_hold(g);
    if (!*err && !fs_access(t, f->entry->node, 2))
        *err = -EACCES;
    return g;
}

struct cgroupns *cgroupns_new(struct task *t, struct userns *owner)
{
    struct cgroupns *ns = kmalloc(sizeof *ns);
    if (ns) {
        ns_new(&ns->ns, NS_CGROUP, owner);
        ns->root = cgroup_of(t);
        ns->root->refs++;
    }
    return ns;
}
