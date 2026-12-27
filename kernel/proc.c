// proc_lookup and proc_next synthesize temporary dentries. Open descriptions
// pin the path, never a task pointer. PIDs only increase within a boot.
#include <kernel/unix.h>
#include <kernel/boot.h>
#include <kernel/anonfd.h>
#include <kernel/mount.h>
#include <kernel/cgroup.h>

static struct dentry *temporary;
static struct dentry *held[16]; // namespace files that paths of this call went through

static struct pidns *pids(struct dentry *d)
{
    return d->node->sb->info ? d->node->sb->info : &init_pidns;
}
static const char *root[] = {"@self",   "@thread-self", "meminfo", "uptime", "loadavg",
                             "version", "version_signature", "cpuinfo",      "stat",    "mounts", "filesystems",
                             "cmdline", "diskstats", "swaps", "vmstat",
#ifdef CONFIG_LOCKSTAT
                             "lockstat",
#endif
                             "/sys", "/net", "/bus", "/device-tree", "/sysvipc", NULL};
static const char *devicetree[] = {"model", "compatible", NULL};
static const char *pidfiles[] = {"cmdline", "comm",    "stat",      "statm",         "status",    "maps",
                                 "/fd",     "/fdinfo", "@cwd",      "@root",         "@exe",      "environ",
                                 "limits",  "auxv",    "smaps",     "smaps_rollup",  "oom_score", "mounts",
                                 "/task",   "mem",     "cgroup",    "loginuid",      "mountinfo", "/ns",
                                 "uid_map", "gid_map", "setgroups", "oom_score_adj", NULL};
static const char *bus[] = {"/input", NULL};
static const char *input[] = {"devices", NULL};
static const char *net[] = {"unix",     "tcp",  "udp",  "raw",  "dev",         "route", "arp",
                            "if_inet6", "tcp6", "udp6", "raw6", "resolv.conf", NULL};
static const char *sys[] = {"/kernel", "/vm", "/user", NULL};
static const char *vm[] = {"overcommit_memory", NULL};
static const char *sysvipc[] = {"msg", "sem", "shm", NULL};
static const char *kernel[] = {"hostname",    "ostype",      "osrelease", "domainname",  "cap_last_cap",
                               "overflowuid", "overflowgid", "pid_max",   "ngroups_max", NULL};
static const char *user[] = {"max_user_namespaces", "max_pid_namespaces", "max_mnt_namespaces", NULL};
static const char *nslinks[] = {"@mnt", "@uts", "@ipc", "@pid", "@net", "@cgroup", "@user", "@pid_for_children", NULL};
static const char *taskdirs[] = {NULL};
static const char *threadfiles[] = {"stat", "status", "comm",  "cmdline",   "cgroup",  "mem",     "maps",      "/ns",
                                    "/fd",  "@cwd",   "@root", "mountinfo", "uid_map", "gid_map", "setgroups", NULL};
#define WRITABLE(s) (same(s, "uid_map") || same(s, "gid_map") || same(s, "setgroups") || same(s, "oom_score_adj"))
static const char *empty[] = {NULL};

struct task *proc_task(unsigned pid)
{
    for (unsigned i = 0; i < task_end; i++)
        if (processes[i] && processes[i]->tid == pid)
            return processes[i];
    return NULL;
}

static char *decimal(char *end, unsigned n)
{
    *end = 0;
    do {
        *--end = '0' + n % 10;
        n /= 10;
    } while (n);
    return end;
}

static struct dentry *node(struct dentry *dir, const char *name, unsigned mode, unsigned pid,
                           unsigned fd)
{
    struct dentry *d = create(NULL, "", mode, NULL);
    if (!d)
        return NULL;
    retain(dir);
    d->parent = dir;
    d->next = temporary;
    temporary = d;
    memcpy(d->name, name, length(name) + 1);
    d->node->pid = pid;
    d->node->fdnum = fd;
    struct task *t = pid ? proc_task(pid) : NULL;
    if (t && !t->proc->undumpable) {
        d->node->uid = t->euid;
        d->node->gid = t->egid;
    }
    d->node->sb = dir->node->sb;
    unsigned ino = dir->node->ino;
    while (*name)
        ino = ino * 33 + *name++;
    d->node->ino = ino | 0x80000000u;
    return d;
}

void proc_cleanup(void)
{
    for (unsigned i = 0; i < 16 && held[i]; i++) {
        release(held[i]);
        held[i] = NULL;
    }
    while (temporary) {
        struct dentry *d = temporary;
        temporary = d->next;
        d->next = NULL;
        release(d);
    }
}

// Directory cookies leave room for fixed entries, then use PID or fd
// directly so slot reuse and reaping cannot shift the cursor.
static const char **children(struct dentry *dir)
{
    if (mounted(dir))
        return root;
    if (dir->node->pid && same(dir->name, "task"))
        return taskdirs;
    if (dir->node->pid && same(dir->parent->name, "task") && dir->parent->node->pid)
        return threadfiles;
    if (dir->node->pid)
        return same(dir->name, "ns") ? nslinks : same(dir->name, "fd") || same(dir->name, "fdinfo") ? empty : pidfiles;
    if (same(dir->name, "device-tree"))
        return devicetree;
    if (same(dir->name, "bus"))
        return bus;
    if (same(dir->name, "input"))
        return input;
    if (same(dir->name, "net"))
        return net;
    if (same(dir->name, "vm"))
        return vm;
    if (same(dir->name, "user"))
        return user;
    if (same(dir->name, "sysvipc"))
        return sysvipc;
    return same(dir->name, "sys") ? sys : kernel;
}

struct dentry *proc_next(struct dentry *dir, long *index)
{
    unsigned pid = dir->node->pid;
    struct task *t = proc_task(pid);
    if (pid && !t)
        return NULL;
    const char **list = children(dir);
    for (long i = 2; list[i - 2]; i++) {
        if (*index != i)
            continue;
        const char *s = list[i - 2];
        unsigned mode = *s == '/' ? DIR | 0555 : *s == '@' ? LINK | 0777 : REG | 0444;
        if (pid && (same(s, "/fd") || same(s, "/fdinfo")))
            mode = DIR | 0500;
        if (pid && (same(s, "environ") || same(s, "auxv")))
            mode = REG | 0400;
        if (pid && same(s, "mem"))
            mode = REG | 0600;
        if (pid && WRITABLE(s))
            mode = REG | 0644;
        return node(dir, s + (*s == '/' || *s == '@'), mode, pid, 0);
    }
    long min = *index - 32;
    char buf[16];
    if (list == root || list == taskdirs) {
        struct task *best = NULL;
        unsigned lowest = 0;
        for (unsigned i = 0; i < task_end; i++) {
            t = processes[i];
            if (!t || (list == root ? t != t->proc->head : t->proc->pid != pid))
                continue;
            unsigned shown = pid_local(pids(dir), t->tid);
            if (shown && shown >= min && (!best || shown < lowest)) {
                best = t;
                lowest = shown;
            }
        }
        if (best) {
            *index = 32L + lowest;
            return node(dir, decimal(buf + 15, lowest), DIR | 0555, best->tid, 0);
        }
    } else if (list == empty) {
        for (long i = min < 0 ? 0 : min; i < t->proc->capacity; i++)
            if (t->proc->files[i]) {
                *index = 32 + i;
                return node(dir, decimal(buf + 15, i),
                            same(dir->name, "fd") ? LINK | 0777 : REG | 0444, pid, i);
            }
    }
    return NULL;
}

struct dentry *proc_lookup(struct task *caller, struct dentry *dir, const char *name)
{
    const char **list = children(dir);
    for (long i = 2; list[i - 2]; i++) {
        const char *s = list[i - 2];
        if (same(name, s + (*s == '/' || *s == '@')))
            return proc_next(dir, &i);
    }
    if (*name >= '0' && *name <= '9') {
        unsigned long n = 0;
        for (const char *p = name; *p; p++) {
            if (*p < '0' || *p > '9' || (n = n * 10 + *p - '0') > INT32_MAX)
                return NULL;
        }
        long i = 32 + n;
        struct dentry *d = proc_next(dir, &i);
        return d && same(name, d->name) ? d : NULL;
    }
    // Pollers retry absent files forever. Log a miss once, off the console.
    static char last[256];
    if (!same(last, name)) {
        size_t n = length(name);
        memcpy(last, name, n < sizeof last ? n + 1 : 1);
        klog(KERN_INFO, "[proc miss] %s %s/%s", caller->comm, dir->name, name);
    }
    return NULL;
}

// Files that show the memory of a process, checked when they are opened.
bool proc_private(struct task *t, struct dentry *d)
{
    if (d->node->sb->kind != PROCFS || !d->node->pid ||
        !(same(d->name, "environ") || same(d->name, "auxv") || same(d->name, "maps") ||
          same(d->parent->name, "fdinfo")))
        return false;
    struct task *target = proc_task(d->node->pid);
    return target && !task_access(t, target);
}

struct file *proc_file(struct dentry *d)
{
    if (!same(d->parent->name, "fd"))
        return NULL;
    struct task *t = proc_task(d->node->pid);
    return t ? getfile(t, d->node->fdnum) : NULL;
}

int proc_link(struct task *caller, struct dentry *d, char *out)
{
    char buf[16];
    if (!d->node->pid) {
        unsigned self = pid_local(pids(d), caller->proc->pid);
        if (!self)
            return -ENOENT;
        char *p = decimal(buf + 15, self);
        memcpy(out, p, length(p) + 1);
        // Preserve the single-thread /proc/self alias for legacy callers.
        if (same(d->name, "thread-self") && (caller->proc->refs > 1 || caller != caller->proc->head)) {
            size_t n = length(p);
            memcpy(out + n, "/task/", 6);
            p = decimal(buf + 15, pid_local(pids(d), caller->tid));
            memcpy(out + n + 6, p, length(p) + 1);
            return n + 6 + length(p);
        }
        return length(p);
    }
    struct task *t = proc_task(d->node->pid);
    if (!t)
        return -ENOENT;
    if (!task_access(caller, t))
        return -EACCES;
    if (same(d->parent->name, "ns")) {
        struct dentry *e = ns_file(t, d->name);
        int n = e ? ns_name(e, out) : -ENOENT;
        release(e);
        return n;
    }
    struct file *f = proc_file(d);
    if (f && f->entry && f->entry->node->sb->kind == NSFS)
        return ns_name(f->entry, out);
    if (f && !f->entry) {
        if (f->socket) {
            char *p = decimal(buf + 15, f->socket->ino);
            memcpy(out, "socket:[", 8);
            memcpy(out + 8, p, length(p));
            memcpy(out + 8 + length(p), "]", 2);
            return 9 + length(p);
        }
        if (!f->pipe) {
            const char *s = f->ops       ? f->ops->name
                            : f->counter ? "anon_inode:[eventfd]"
                            : f->uring   ? "anon_inode:[io_uring]"
                            : f->pidfd   ? "anon_inode:[pidfd]"
                            : f->notify  ? "anon_inode:inotify"
                                         : "anon_inode:[eventpoll]";
            memcpy(out, s, length(s) + 1);
            return length(s);
        }
        char *p = decimal(buf + 15, pipe_id(f));
        memcpy(out, "anon_inode:[pipe:", 17);
        memcpy(out + 17, p, length(p));
        memcpy(out + 17 + length(p), "]", 2);
        return 18 + length(p);
    }
    struct dentry *target = f                       ? f->entry
                            : same(d->name, "exe")  ? t->proc->exe
                            : same(d->name, "cwd")  ? t->proc->fs->cwd
                            : same(d->name, "root") ? t->proc->fs->root
                                                    : NULL;
    if (target && target == caller->proc->fs->cwd && target->node->pid == caller->proc->pid &&
        TYPE(target) == DIR && target->parent && mounted(target->parent)) {
        memcpy(out, "/proc/self", 11);
        return 10;
    }
    if (target && target->node->sb->kind == SHMFS) {
        unsigned n = length(target->name);
        *out = '/';
        memcpy(out + 1, target->name, n);
        memcpy(out + 1 + n, " (deleted)", 11);
        return n + 11;
    }
    struct mount *m = f                       ? f->mnt
                      : same(d->name, "cwd")  ? t->proc->fs->cwdmnt
                      : same(d->name, "root") ? t->proc->fs->rootmnt
                                              : t->proc->exemnt;
    return target && m ? path_at(caller, m, target, out) : path_of(caller, target, out);
}

// Links below /proc/PID lead to the object, even if no path does.
bool proc_jump(struct task *caller, struct dentry *d, struct mount **m, struct dentry **out)
{
    struct task *t = d->node->pid ? proc_task(d->node->pid) : NULL;
    if (!t || !t->proc->refs || !task_access(caller, t))
        return false;
    if (same(d->parent->name, "ns")) {
        unsigned i = 0;
        while (i < 16 && held[i])
            i++;
        if (i == 16 || !ns_mount() || !(held[i] = ns_file(t, d->name)))
            return false;
        *m = ns_mount();
        *out = held[i];
        return true;
    }
    struct file *f = proc_file(d);
    struct dentry *to = f                       ? f->entry
                        : same(d->name, "cwd")  ? t->proc->fs->cwd
                        : same(d->name, "root") ? t->proc->fs->root
                        : same(d->name, "exe")  ? t->proc->exe
                                                : NULL;
    if (!to)
        return false;
    struct mount *at = f                       ? f->mnt
                       : same(d->name, "cwd")  ? t->proc->fs->cwdmnt
                       : same(d->name, "root") ? t->proc->fs->rootmnt
                                               : t->proc->exemnt;
    *m = at ? at : mount_of(t, to);
    *out = to;
    return true;
}
