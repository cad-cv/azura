// The files of control groups. fields lists them, show prints one and
// cgroup_write parses what is written. A controller's files exist where the
// parent group enabled it in cgroup.subtree_control.
#include <kernel/driver.h>
#include <kernel/timer.h>
#include <kernel/cgroup.h>
#include <kernel/nodefs.h>
#include <kernel/notify.h>
#include <kernel/smp.h>

#define GROUPS 256
enum field { CONTROLLERS, CONTROL, PROCS, THREADS, TYPE_FILE, EVENTS, FREEZE, KILL, STAT, DEPTH, DESCENDANTS, CPU_STAT,
             PIDS_MAX, PIDS_CURRENT, PIDS_PEAK, PIDS_EVENTS, MEM_MAX, MEM_HIGH, MEM_LOW, MEM_MIN, MEM_CURRENT, MEM_PEAK,
             MEM_EVENTS, MEM_STAT, MEM_GROUP, SWAP_MAX, SWAP_CURRENT, CPU_MAX, CPU_WEIGHT, CPU_NICE };
static const struct { const char *name; unsigned control, mode; } fields[] = { // control 8: not in the first group
    {"cgroup.controllers", 0, 0444}, {"cgroup.subtree_control", 0, 0644}, {"cgroup.procs", 0, 0644},
    {"cgroup.threads", 0, 0644}, {"cgroup.type", 8, 0444}, {"cgroup.events", 8, 0444}, {"cgroup.freeze", 8, 0644},
    {"cgroup.kill", 8, 0200}, {"cgroup.stat", 0, 0444}, {"cgroup.max.depth", 0, 0644},
    {"cgroup.max.descendants", 0, 0644}, {"cpu.stat", 0, 0444}, {"pids.max", CG_PIDS, 0644},
    {"pids.current", CG_PIDS, 0444}, {"pids.peak", CG_PIDS, 0444}, {"pids.events", CG_PIDS, 0444},
    {"memory.max", CG_MEMORY, 0644}, {"memory.high", CG_MEMORY, 0644}, {"memory.low", CG_MEMORY, 0644},
    {"memory.min", CG_MEMORY, 0644}, {"memory.current", CG_MEMORY, 0444}, {"memory.peak", CG_MEMORY, 0444},
    {"memory.events", CG_MEMORY, 0444}, {"memory.stat", CG_MEMORY, 0444}, {"memory.oom.group", CG_MEMORY, 0644},
    {"memory.swap.max", CG_MEMORY, 0644}, {"memory.swap.current", CG_MEMORY, 0444}, {"cpu.max", CG_CPU, 0644},
    {"cpu.weight", CG_CPU, 0644}, {"cpu.weight.nice", CG_CPU, 0644}};
#define FIELDS (sizeof fields / sizeof *fields)
static const char *const names[] = {"cpu", "memory", "pids"};
static struct superblock hierarchy = {.kind = CGROUPFS, .dev = 5, .source = "cgroup2", .type = "cgroup2", .mounts = 1};
static struct cgroup *groups[GROUPS] = {[1] = &root_cgroup};
static struct task *reader;

struct cgroup *cgroup_node(struct dentry *d)
{
    return groups[d->node->arg >> 8];
}

static void limit(uint64_t value, unsigned unit)
{
    if (value == UNLIMITED)
        emit("max\n");
    else
        emit("%l\n", value * unit);
}

static void list(unsigned mask)
{
    const char *gap = "";
    for (unsigned i = 0; i < 3; i++)
        if (mask >> i & 1) {
            emit("%s%s", gap, names[i]);
            gap = " ";
        }
    emit("\n");
}

static void members(struct cgroup *g, bool threads)
{
    for (unsigned i = 0; i < task_end; i++) {
        struct task *t = processes[i];
        if (!t || t->proc->cgroup != g || !t->proc->refs || (threads ? !t->saved : t != t->proc->head))
            continue;
        emit("%u\n", pid_out(reader, threads ? t->tid : t->proc->pid)); // 0 if the reader cannot see it
    }
}

static unsigned below(struct cgroup *g)
{
    unsigned n = 0;
    for (unsigned i = 2; i < GROUPS; i++)
        n += groups[i] && groups[i] != g && cgroup_inside(groups[i], g);
    return n;
}

static void show(struct inode *n)
{
    struct cgroup *g = groups[n->arg >> 8];
    uint64_t user, system;
    if (!g)
        return;
    switch ((enum field)(n->arg & 255)) {
    case CONTROLLERS: list(g->parent ? g->parent->control : CG_ALL); break;
    case CONTROL: list(g->control); break;
    case PROCS: members(g, false); break;
    case THREADS: members(g, true); break;
    case TYPE_FILE: emit("domain\n"); break;
    case EVENTS: {
        bool frozen = false;
        for (struct cgroup *c = g; c; c = c->parent)
            frozen |= c->frozen;
        emit("populated %u\nfrozen %u\n", (unsigned)!!g->processes, (unsigned)frozen);
        break;
    }
    case FREEZE: emit("%u\n", (unsigned)g->frozen); break;
    case STAT: emit("nr_descendants %u\nnr_dying_descendants 0\n", below(g)); break;
    case DEPTH: case DESCENDANTS: case SWAP_MAX: emit("max\n"); break;
    case CPU_STAT:
        cgroup_usage(g, &user, &system);
        emit("usage_usec %l\nuser_usec %l\nsystem_usec %l\n", (user + system) / 1000, user / 1000, system / 1000);
        emit("nr_periods %l\nnr_throttled %l\nthrottled_usec %l\n", g->periods, g->throttles, g->throttled_ns / 1000);
        break;
    case PIDS_MAX: limit(g->pids_max, 1); break;
    case PIDS_CURRENT: emit("%u\n", g->tasks); break;
    case PIDS_PEAK: emit("%l\n", g->pids_peak); break;
    case PIDS_EVENTS: emit("max %l\n", g->pids_hits); break;
    case MEM_MAX: limit(g->memory_max, PAGE_SIZE); break;
    case MEM_HIGH: limit(g->memory_high, PAGE_SIZE); break;
    case MEM_LOW: limit(g->memory_low, PAGE_SIZE); break;
    case MEM_MIN: limit(g->memory_min, PAGE_SIZE); break;
    case MEM_CURRENT: emit("%l\n", cgroup_memory(g) * PAGE_SIZE); break;
    case MEM_PEAK:
        cgroup_memory(g);
        emit("%l\n", g->memory_peak * PAGE_SIZE);
        break;
    case MEM_EVENTS:
        emit("low 0\nhigh 0\nmax %l\noom %l\noom_kill %l\noom_group_kill 0\n", g->max_hits, g->max_hits, g->oom_kill);
        break;
    case MEM_STAT: emit("anon %l\nfile 0\nkernel 0\nshmem 0\n", cgroup_memory(g) * PAGE_SIZE); break;
    case MEM_GROUP: emit("%u\n", (unsigned)g->oom_group); break;
    case SWAP_CURRENT: emit("0\n"); break;
    case CPU_MAX:
        if (g->quota == UNLIMITED)
            emit("max %l\n", g->period / 1000);
        else
            emit("%l %l\n", g->quota / 1000, g->period / 1000);
        break;
    case CPU_WEIGHT: emit("%u\n", g->weight); break;
    case CPU_NICE: emit("0\n"); break;
    default: break;
    }
}

// Files of the controllers in mask, all belonging to the owner of the directory.
static bool add_files(struct cgroup *g, unsigned mask)
{
    for (unsigned i = 0; i < FIELDS; i++) {
        unsigned c = fields[i].control;
        if (mask & CG_ALL ? !(c & mask) : c && (c != 8 || !g->parent))
            continue;
        struct dentry *d = node_file(g->dir, fields[i].name, show, (uintptr_t)g->id << 8 | i);
        if (!d)
            return false;
        d->node->mode = REG | fields[i].mode;
        d->node->uid = g->dir->node->uid;
        d->node->gid = g->dir->node->gid;
    }
    return true;
}

static void reset(struct cgroup *g, unsigned mask)
{
    if (mask & CG_PIDS)
        g->pids_max = UNLIMITED;
    if (mask & CG_MEMORY) {
        cgroup_bounded -= g->memory_max != UNLIMITED;
        g->memory_max = g->memory_high = UNLIMITED;
        g->memory_low = g->memory_min = 0;
    }
    if (mask & CG_CPU) {
        cgroup_quotas -= g->quota != UNLIMITED;
        cgroup_limits -= g->quota != UNLIMITED;
        cgroup_weights -= g->weight != 100;
        g->quota = UNLIMITED;
        g->throttled = false;
        g->weight = 100;
    }
}

static void drop_files(struct cgroup *g, unsigned mask)
{
    for (struct dentry *d = g->dir->children, *next; d; d = next) {
        next = d->next;
        if (TYPE(d) == DIR || !(fields[d->node->arg & 255].control & mask))
            continue;
        d->node->arg = 0;
        prune_node(d);
    }
    reset(g, mask);
}

// One hierarchy. Every mount shows it from the root of the caller's namespace.
struct dentry *cgroup_tree(struct task *t, struct superblock **sb)
{
    if (!root_cgroup.dir) {
        struct dentry *d = create(NULL, "", DIR | 0755, NULL);
        if (!d)
            return NULL;
        d->node->sb = &hierarchy;
        d->node->arg = 1 << 8;
        hierarchy.root = root_cgroup.dir = d;
        if (!add_files(&root_cgroup, 0)) {
            root_cgroup.dir = hierarchy.root = NULL;
            return NULL;
        }
    }
    *sb = &hierarchy;
    return t ? ((struct cgroupns *)t->ns->of[NS_CGROUP])->root->dir : root_cgroup.dir;
}

// The last mount is gone. Without groups the files are not worth keeping.
void cgroup_unmounted(void)
{
    struct dentry *d = root_cgroup.dir;
    if (!d || root_cgroup.children)
        return;
    while (d->children)
        prune_node(d->children);
    root_cgroup.dir = hierarchy.root = NULL;
    release(d);
}

int cgroup_mkdir(struct task *t, struct dentry *parent, const char *name, unsigned mode)
{
    struct cgroup *up = cgroup_node(parent);
    unsigned id = 2;
    if (!up)
        return -ENOENT;
    for (const char *c = name; *c; c++)
        if (*c == '\n')
            return -EINVAL;
    while (id < GROUPS && groups[id])
        id++;
    if (id == GROUPS)
        return -EAGAIN;
    struct cgroup *g = kmalloc(sizeof *g);
    if (!g)
        return -ENOMEM;
    *g = root_cgroup;
    g->parent = up;
    g->id = id;
    g->control = 0;
    g->refs = g->processes = g->tasks = 0;
    g->children = NULL;
    g->user_ns = g->system_ns = g->memory_peak = g->pids_peak = 0;
    if (!(g->dir = create(parent, name, DIR | mode, NULL))) {
        kfree(g);
        return -ENOMEM;
    }
    fs_owner(t, g->dir);
    g->dir->node->arg = (uintptr_t)id << 8;
    groups[id] = g;
    g->sibling = up->children;
    up->children = g;
    if (!add_files(g, 0) || (up->control && !add_files(g, up->control))) {
        cgroup_rmdir(g->dir);
        return -ENOMEM;
    }
    notify_entry(g->dir, N_CREATE, 0);
    return 0;
}

int cgroup_rmdir(struct dentry *d)
{
    struct cgroup *g = cgroup_node(d);
    if (TYPE(d) != DIR)
        return -ENOTDIR;
    if (!g || !g->parent || d->mounts || g->children || g->processes || g->refs)
        return -EBUSY;
    reset(g, CG_ALL);
    cgroup_freeze(g, false);
    struct cgroup **p = &g->parent->children;
    while (*p != g)
        p = &(*p)->sibling;
    *p = g->sibling;
    groups[g->id] = NULL;
    g->dir->node->arg = 0;
    for (struct dentry *c = d->children; c; c = c->next)
        c->node->arg = 0;
    kfree(g);
    prune_node(d);
    return 0;
}

static bool number(const char **s, uint64_t *out)
{
    const char *p = *s;
    uint64_t n = 0;
    if (!memcmp(p, "max", 3)) {
        *out = UNLIMITED;
        *s = p + 3;
        return true;
    }
    if (*p < '0' || *p > '9')
        return false;
    while (*p >= '0' && *p <= '9') {
        if (n > INT64_MAX / 10)
            return false;
        n = n * 10 + *p++ - '0';
    }
    *s = p;
    *out = n;
    return true;
}

static long control(struct cgroup *g, const char *s)
{
    unsigned on = 0, off = 0;
    while (*s) {
        while (*s == ' ')
            s++;
        if (!*s)
            break;
        char sign = *s++;
        unsigned i = 0, n = 0;
        while (s[n] && s[n] != ' ')
            n++;
        while (i < 3 && (length(names[i]) != n || memcmp(names[i], s, n)))
            i++;
        if (i == 3 || (sign != '+' && sign != '-'))
            return -EINVAL;
        *(sign == '+' ? &on : &off) |= 1u << i;
        s += n;
    }
    on &= ~g->control;
    off &= g->control;
    if (on & ~(g->parent ? g->parent->control : CG_ALL))
        return -ENOENT;
    for (struct cgroup *c = g->children; c; c = c->sibling)
        if (c->control & off)
            return -EBUSY;
    if (on && g->parent) { // processes stay in the leaves
        unsigned inner = 0;
        for (struct cgroup *c = g->children; c; c = c->sibling)
            inner += c->processes;
        if (g->processes > inner)
            return -EBUSY;
    }
    for (struct cgroup *c = g->children; c; c = c->sibling) {
        if (off)
            drop_files(c, off);
        if (on && !add_files(c, on)) {
            drop_files(c, on);
            return -ENOMEM;
        }
    }
    g->control = (g->control | on) & ~off;
    return 0;
}

static long bandwidth(struct cgroup *g, const char *s)
{
    uint64_t quota, period = g->period / 1000;
    if (!number(&s, &quota))
        return -EINVAL;
    while (*s == ' ')
        s++;
    if (*s && (!number(&s, &period) || *s))
        return -EINVAL;
    if (period < 1000 || period > 1000000 || (quota != UNLIMITED && (quota < 1000 || quota > 1000000000)))
        return -EINVAL;
    int more = (quota != UNLIMITED) - (g->quota != UNLIMITED);
    cgroup_quotas += more;
    cgroup_limits += more;
    uint64_t user, system;
    cgroup_usage(g, &user, &system);
    g->quota = quota == UNLIMITED ? quota : quota * 1000;
    g->period = period * 1000;
    g->window = monotonic_ns();
    g->spent = user + system;
    g->throttled = false;
    return 0;
}

static void bound(struct cgroup *g, uint64_t pages)
{
    cgroup_bounded += (pages != UNLIMITED) - (g->memory_max != UNLIMITED);
    g->memory_max = pages;
    g->budget = 0; // measure at the next page
}

long cgroup_write(struct task *t, struct dentry *d, uintptr_t from, size_t len)
{
    char text[128];
    size_t total = len;
    struct cgroup *g = cgroup_node(d);
    enum field field = d->node->arg & 255;
    if (!g)
        return -ENODEV;
    if (len >= sizeof text)
        return -E2BIG;
    if (copy_from_user(&t->proc->mm->space, text, from, len))
        return -EFAULT;
    while (len && (text[len - 1] == '\n' || text[len - 1] == ' ' || !text[len - 1]))
        text[--len] = 0;
    text[len] = 0;
    const char *s = text;
    uint64_t n = 0;
    long err = 0;
    if (field == CONTROL)
        err = control(g, text);
    else if (field == CPU_MAX)
        err = bandwidth(g, text);
    else if (!number(&s, &n))
        return -EINVAL;
    else {
        // memory accepts K, M and G
        unsigned shift = *s == 'K' || *s == 'k' ? 10 : *s == 'M' || *s == 'm' ? 20 : *s == 'G' || *s == 'g' ? 30 : 0;
        if (shift && field >= MEM_MAX && field <= SWAP_MAX && s++)
            n = n == UNLIMITED ? n : n << shift;
        if (*s)
            return -EINVAL;
        uint64_t pages = n == UNLIMITED ? n : n / PAGE_SIZE;
        switch (field) {
        case PROCS: err = n > INT32_MAX ? -EINVAL : cgroup_move(t, g, n); break;
        case THREADS: err = -EOPNOTSUPP; break;
        case FREEZE:
            if (n > 1)
                return -ERANGE;
            cgroup_freeze(g, n);
            break;
        case KILL:
            if (n != 1)
                return -ERANGE;
            cgroup_kill(g);
            break;
        case PIDS_MAX: g->pids_max = n; break;
        case MEM_MAX: bound(g, pages); break;
        case MEM_HIGH: g->memory_high = pages; break;
        case MEM_LOW: g->memory_low = pages; break;
        case MEM_MIN: g->memory_min = pages; break;
        case MEM_GROUP:
            if (n > 1)
                return -EINVAL;
            g->oom_group = n;
            break;
        case CPU_WEIGHT:
            if (!n || n > 10000)
                return -ERANGE;
            cgroup_weights += (n != 100) - (g->weight != 100);
            g->weight = n;
            sched_weighted = true; // the scheduler clears it when nothing differs
            break;
        case DEPTH: case DESCENDANTS: case SWAP_MAX: break;
        default: return -EOPNOTSUPP;
        }
    }
    return err ? err : (long)total;
}

long cgroup_read(struct task *t, struct inode *n, uintptr_t dst, size_t len, long *pos)
{
    if (!groups[n->arg >> 8])
        return -ENODEV;
    reader = t;
    return stream_read(t, n, dst, len, pos);
}
