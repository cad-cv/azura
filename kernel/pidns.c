// PID namespaces. The kernel works with the numbers of the first one. Every
// other namespace maps the global numbers it can see to its own ones.
#include <kernel/boot.h>
#include <kernel/disk.h>
#include <kernel/ns.h>
#include <kernel/signal.h>
#include <kernel/smp.h>

struct pidns init_pidns = {.ns = {.refs = 1, .kind = NS_PID, .ino = 0xeffffffc, .owner = &init_userns}};

// One number of one task, found by either side.
struct pid_entry {
    struct pidns *ns;
    unsigned global, local;
    bool alive;
    struct pid_entry *next[2]; // in by_global and by_local
    struct pid_entry *peer, **prev; // the others of the namespace
};
#define BUCKETS (MAX_TASKS / 4)
static struct pid_entry *names[2][BUCKETS];
enum { BY_GLOBAL, BY_LOCAL };

static struct pid_entry **bucket(unsigned by, struct pidns *ns, unsigned number)
{
    // A task has few names, so those of one global number may share a bucket.
    uint64_t salt = by == BY_LOCAL ? (uintptr_t)ns / 16 : 0;
    return &names[by][((number + salt * 31) * 2654435769u & UINT32_MAX) * BUCKETS >> 32];
}

static struct pid_entry *find(struct pidns *ns, unsigned by, unsigned number)
{
    struct pid_entry *e = *bucket(by, ns, number);
    while (e && (e->ns != ns || (by == BY_GLOBAL ? e->global : e->local) != number))
        e = e->next[by];
    return e;
}

static void forget(struct pid_entry *e)
{
    for (unsigned by = 0; by < 2; by++) {
        struct pid_entry **p = bucket(by, e->ns, by == BY_GLOBAL ? e->global : e->local);
        while (*p != e)
            p = &(*p)->next[by];
        *p = e->next[by];
    }
    if ((*e->prev = e->peer))
        e->peer->prev = e->prev;
    e->ns->count--;
    kfree(e);
}

unsigned pid_local(struct pidns *ns, unsigned global)
{
    if (!ns->level)
        return global;
    struct pid_entry *e = global ? find(ns, BY_GLOBAL, global) : NULL;
    return e ? e->local : 0;
}

unsigned pid_global(struct pidns *ns, unsigned local)
{
    if (!ns->level)
        return local;
    struct pid_entry *e = local ? find(ns, BY_LOCAL, local) : NULL;
    return e ? e->global : 0;
}

void pidns_free(struct pidns *ns)
{
    while (ns->names)
        forget(ns->names);
}

static void mark(struct pidns *ns, unsigned global)
{
    struct pid_entry *e = find(ns, BY_GLOBAL, global);
    if (e)
        e->alive = true;
}

// Numbers stay while a task, group or session has them. Nobody tells when
// that ends, so look at all tasks each time the names have doubled.
static void sweep(struct pidns *ns)
{
    TASK_EACH(i) {
        struct task *t = processes[i];
        if (!t)
            continue;
        mark(ns, t->tid);
        mark(ns, t->proc->pid);
        mark(ns, t->proc->pgid);
        mark(ns, t->proc->sid);
    }
    for (struct pid_entry *e = ns->names, *next; e; e = next) {
        next = e->peer;
        if (!e->alive)
            forget(e);
        else
            e->alive = false;
    }
    ns->limit = ns->count * 2 + 64;
}

struct pidns *pidns_new(struct pidns *parent, struct userns *owner)
{
    struct pidns *ns = parent->level + 1 < PID_LEVELS ? kmalloc(sizeof *ns) : NULL;
    if (!ns)
        return NULL;
    memset(ns, 0, sizeof *ns);
    ns_new(&ns->ns, NS_PID, owner);
    ns->parent = parent;
    ns_get(&parent->ns);
    ns->level = parent->level + 1;
    return ns;
}

static int number(struct pidns *ns, unsigned global, unsigned wanted)
{
    if (ns->count >= ns->limit)
        sweep(ns);
    struct pid_entry *e = wanted ? find(ns, BY_LOCAL, wanted) : NULL;
    if (e && tid_used(e->global))
        return -EEXIST;
    if (e)
        forget(e);
    if (!(e = kmalloc(sizeof *e)))
        return -ENOMEM;
    if (!wanted) {
        do
            ns->last = ns->last >= INT32_MAX ? 2 : ns->last + 1;
        while (find(ns, BY_LOCAL, ns->last));
        wanted = ns->last;
    }
    *e = (struct pid_entry){.ns = ns, .global = global, .local = wanted, .peer = ns->names, .prev = &ns->names};
    for (unsigned by = 0; by < 2; by++) {
        struct pid_entry **p = bucket(by, ns, by == BY_GLOBAL ? global : wanted);
        e->next[by] = *p;
        *p = e;
    }
    if (e->peer)
        e->peer->prev = &e->peer;
    ns->names = e;
    ns->count++;
    return 0;
}

// clone3 can choose a global number that some task had before.
static void vacate(unsigned global)
{
    for (struct pid_entry *e = *bucket(BY_GLOBAL, NULL, global), *next; e; e = next) {
        next = e->next[BY_GLOBAL];
        if (e->global == global)
            forget(e);
    }
}

// Name a new task in ns and all above it. wanted lists chosen numbers from the
// innermost namespace on. Entries of a clone that fails expire by themselves.
int pid_assign(struct pidns *ns, unsigned global, const int *wanted, unsigned levels)
{
    if (ns->dead)
        return -ENOMEM;
    vacate(global);
    for (unsigned i = 0; ns->level; i++, ns = ns->parent) {
        int err = number(ns, global, i < levels ? wanted[i] : 0);
        if (err)
            return err;
    }
    return 0;
}

bool pid_visible(struct pidns *ns, struct task *t)
{
    struct pidns *p = pidns_of(t);
    while (p->level > ns->level)
        p = p->parent;
    return p == ns;
}

struct task *find_task(struct task *t, unsigned local)
{
    unsigned global = pid_in(t, local);
    return global ? proc_task(global) : NULL;
}

// Everything in the namespace dies with its first process.
void pidns_kill(struct task *init)
{
    struct pidns *ns = init->proc->pidns;
    ns->dead = true;
    for (unsigned i = 0; i < task_end; i++) {
        struct task *t = processes[i];
        if (t && t != init && t == t->proc->head && t->proc->refs && pid_visible(ns, t))
            signal_send(t, (struct siginfo){.signo = 9, .code = 128});
    }
}
