// Control groups, version 2 only. kernel/cgroup.c has the tree, membership and
// limits, kernel/cgroupfs.c its files. Every process belongs to one group.
#pragma once
#include <kernel/ns.h>

#define PERIOD_NS 100000000UL
#define UNLIMITED UINT64_MAX
struct cgroup {
    struct cgroup *parent, *children, *sibling;
    struct dentry *dir;
    unsigned refs, id;            // refs: namespaces rooted here
    unsigned processes, tasks;    // with those of the groups below
    bool removed, frozen, throttled, oom_group;
    unsigned control;             // controllers its children may use
    unsigned weight;
    unsigned long pids_max, pids_peak, pids_hits;
    size_t memory_max, memory_high, memory_low, memory_min, memory_peak; // pages
    long budget;                  // pages until usage is measured again
    unsigned long max_hits, oom_kill;
    uint64_t quota, period;       // ns
    uint64_t user_ns, system_ns;  // of processes that left
    uint64_t window, spent, since, periods, throttles, throttled_ns;
};
extern struct cgroup root_cgroup;
// How many groups have a quota or are frozen, a quota, a weight, a memory limit.
extern unsigned cgroup_limits, cgroup_quotas, cgroup_weights, cgroup_bounded;
enum { CG_CPU = 1, CG_MEMORY = 2, CG_PIDS = 4, CG_ALL = 7 };

static inline struct cgroup *cgroup_of(struct task *t)
{
    return t->proc->cgroup ? t->proc->cgroup : &root_cgroup;
}
int cgroup_admit(struct task *, struct cgroup *); // a new task, 0 or -EAGAIN
void cgroup_join(struct task *child, struct cgroup *); // a whole process
void cgroup_leave(struct process *);
void cgroup_count(struct process *, int tasks);
bool cgroup_halted(struct task *); // frozen or out of its quota
uint64_t cgroup_next(void); // end of the first throttled period
void cgroup_tick(uint64_t now);
void cgroup_usage(struct cgroup *, uint64_t *user, uint64_t *system);
struct cgroup *cgroup_full(struct task *, unsigned pages);
void cgroup_spend(struct task *, unsigned pages);
unsigned cgroup_share(struct task *, unsigned weight);
size_t cgroup_memory(struct cgroup *); // pages
struct cgroup *cgroup_fd(struct task *, int fd, int *err);
int cgroup_path(struct cgroup *, struct cgroup *root, char *out);
void cgroup_changed(struct cgroup *, const char *file);
int cgroup_move(struct task *, struct cgroup *to, unsigned pid);
void cgroup_kill(struct cgroup *);
void cgroup_freeze(struct cgroup *, bool);
bool cgroup_inside(struct cgroup *, struct cgroup *top);

struct dentry *cgroup_tree(struct task *, struct superblock **);
void cgroup_unmounted(void);
int cgroup_mkdir(struct task *, struct dentry *parent, const char *name, unsigned mode);
int cgroup_rmdir(struct dentry *);
long cgroup_read(struct task *, struct inode *, uintptr_t, size_t, long *pos);
long cgroup_write(struct task *, struct dentry *, uintptr_t, size_t);
struct cgroup *cgroup_node(struct dentry *);
