// Namespaces. Every kind starts with struct ns and is counted. A task has one
// set for the kinds below NS_USER and a user namespace, a process a PID one.
// kernel/ns.c has clone, unshare, setns and the files of /proc/PID/ns.
#pragma once
#include <kernel/user.h>

enum ns_kind { NS_MNT, NS_UTS, NS_IPC, NS_PID, NS_NET, NS_CGROUP, NS_USER, NS_KINDS };
struct userns;
struct ns {
    unsigned refs;
    enum ns_kind kind;
    unsigned ino;
    struct userns *owner;
    struct dentry *file; // the open or mounted /proc/PID/ns file, not counted
};
struct nsset { // of[NS_PID] is where children go
    unsigned refs;
    struct ns *of[NS_USER];
};
#define ID_RANGES 32
struct idmap {
    unsigned count;
    struct idrange { unsigned first, lower, count, kernel; } range[ID_RANGES];
};
struct userns {
    struct ns ns;
    struct userns *parent;
    unsigned level, uid, gid; // creator, in kernel IDs
    bool deny_groups;
    struct idmap uids, gids;
};
#define PID_LEVELS 8
struct pidns {
    struct ns ns;
    struct pidns *parent;
    unsigned level, last;
    struct process *init;
    bool dead;
    struct pid_entry *names; // numbers of its tasks, none in the first namespace
    unsigned count, limit;   // of the names, and when to look for old ones
};
struct utsns {
    struct ns ns;
    char node[65], domain[65];
};
struct cgroupns {
    struct ns ns;
    struct cgroup *root;
};
extern struct userns init_userns;
extern struct pidns init_pidns;
extern struct utsns init_utsns;
extern struct nsset init_nsset;

void ns_start(struct task *, struct task *parent); // from cred_start
void ns_exit(struct task *);
long ns_prepare(struct task *, uint64_t flags, struct userns **, struct nsset **); // sets for a child
void ns_commit(struct task *child, uint64_t flags, struct userns *, struct nsset *);
void ns_cancel(struct userns *, struct nsset *);
// Nearly every task is in the first ones, which nobody frees. Counting them
// would only move the line from CPU to CPU, and sharers of the kernel lock
// start and end only tasks that are in no other ones.
static inline bool ns_static(const struct ns *ns)
{
    return ns == &init_userns.ns || ns == &init_pidns.ns;
}
static inline struct ns *ns_get(struct ns *ns)
{
    if (ns && !ns_static(ns))
        ns->refs++;
    return ns;
}
void ns_free(struct ns *); // the last reference is gone
static inline void ns_put(struct ns *ns)
{
    if (ns && !ns_static(ns) && !--ns->refs)
        ns_free(ns);
}
void ns_new(struct ns *, enum ns_kind, struct userns *owner);
#define NS_FLAGS 0x7e020080UL // CLONE_NEW* without NEWTIME
struct mount *ns_mount(void); // where the files of namespaces live
long unshare_call(struct task *, uint64_t *);
long setns_call(struct task *, uint64_t *);
int ns_ioctl(struct task *, struct dentry *, unsigned cmd, uintptr_t);
struct dentry *ns_file(struct task *target, const char *name);
struct dentry *ns_dentry(struct ns *);
int ns_name(struct dentry *, char *out);
extern const char *const ns_names[]; // files of /proc/PID/ns

bool ns_capable(struct task *, struct userns *, enum capability);
bool own_capable(struct task *, enum capability); // in the caller's user namespace
bool inode_capable(struct task *, struct inode *, enum capability);
unsigned uid_in(struct task *, unsigned), gid_in(struct task *, unsigned);   // UINT32_MAX if unmapped
unsigned uid_out(struct task *, unsigned), gid_out(struct task *, unsigned); // 65534 if unmapped
bool uid_known(struct task *, unsigned), gid_known(struct task *, unsigned);
struct userns *userns_new(struct task *, long *err);
long idmap_write(struct task *, struct task *target, const char *name, uintptr_t, size_t, long pos);
void idmap_show(struct task *reader, struct task *target, const char *name);

void pidns_free(struct pidns *);
struct pidns *pidns_new(struct pidns *parent, struct userns *owner);
int pid_assign(struct pidns *, unsigned global, const int *wanted, unsigned levels);
unsigned pid_local(struct pidns *, unsigned global), pid_global(struct pidns *, unsigned local); // 0: none
static inline struct pidns *pidns_of(struct task *t)
{
    return t->proc->pidns ? t->proc->pidns : &init_pidns;
}
static inline unsigned pid_out(struct task *t, unsigned global)
{
    return pidns_of(t) == &init_pidns ? global : pid_local(t->proc->pidns, global);
}
static inline unsigned pid_in(struct task *t, unsigned local)
{
    return pidns_of(t) == &init_pidns ? local : pid_global(t->proc->pidns, local);
}
bool pid_visible(struct pidns *, struct task *);
static inline bool pid_init(struct process *p) // PID 1 of its namespace
{
    return p->pid == 1 || (p->pidns && p->pidns->init == p);
}
// SIGKILL and SIGSTOP from inside do nothing to the init of a namespace.
static inline bool pid_immune(struct task *from, struct task *t, int sig)
{
    return (sig == 9 || sig == 19) && t->proc->pid != 1 && pid_init(t->proc) && pidns_of(from) == t->proc->pidns;
}
void pidns_kill(struct task *init); // its init is exiting
struct task *find_task(struct task *caller, unsigned local); // by the caller's numbers
struct utsns *uts_of(struct task *);
struct ns *ipcns_new(struct userns *);
void ipcns_free(struct ns *);
struct ns *netns_new(struct userns *);
void netns_free(struct ns *);
extern struct ipcns init_ipcns; // include/kernel/ipc.h
extern struct netns init_netns; // include/kernel/unix.h
struct cgroupns *cgroupns_new(struct task *, struct userns *);
