// proc_read streams the requested window from live state under SVC exclusion.
// emit formats unsigned counters, masks and paths without allocating pages.
#include <kernel/lockstat.h>
#include <kernel/swap.h>
#include <kernel/driver.h>
#include <kernel/unix.h>
#include <kernel/tty.h>
#include <kernel/boot.h>
#include <kernel/smp.h>
#include <kernel/disk.h>
#include <kernel/ipc.h>
#include <kernel/signal.h>
#include <kernel/cgroup.h>
#include <kernel/mount.h>
#include <kernel/timer.h>
#include <kernel/nodefs.h>
#include <stdarg.h>

static struct {
    struct space *space; // NULL for stream_capture
    uintptr_t dst;
    size_t skip, left, done;
    int err;
} stream;

static void bytes(const void *p, size_t n)
{
    if (stream.skip >= n) {
        stream.skip -= n;
        return;
    }
    n -= stream.skip;
    if (n > stream.left)
        n = stream.left;
    if (!n || stream.err)
        return;
    if (stream.space)
        stream.err = copy_to_user(stream.space, stream.dst + stream.done, (const char *)p + stream.skip, n);
    else
        memcpy((char *)stream.dst + stream.done, (const char *)p + stream.skip, n);
    stream.skip = 0;
    if (!stream.err) {
        stream.left -= n;
        stream.done += n;
    }
}

void emit(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    while (*fmt) {
        const char *s = fmt;
        while (*fmt && *fmt != '%')
            fmt++;
        bytes(s, fmt - s);
        if (!*fmt)
            break;
        fmt++;
        unsigned width = 0;
        while (*fmt >= '0' && *fmt <= '9')
            width = width * 10 + *fmt++ - '0';
        char c = *fmt++;
        if (c == 's') {
            s = va_arg(ap, const char *);
            bytes(s, length(s));
        } else {
            unsigned base = c == 'x' ? 16 : c == 'o' ? 8 : 10;
            uint64_t n = c == 'u' ? va_arg(ap, unsigned) : va_arg(ap, uint64_t);
            char buf[32];
            unsigned i = sizeof buf;
            do {
                buf[--i] = "0123456789abcdef"[n % base];
                n /= base;
            } while (n || sizeof buf - i < width);
            bytes(buf + i, sizeof buf - i);
        }
    }
    va_end(ap);
}

static const char *state(struct task *t)
{
    return t->state == ZOMBIE ? "Z" : t->trace.stop ? "t" : held(t) ? "T" : t->state == WAITING ? "S" : "R";
}

// The number of a thread at one level of its namespaces.
static unsigned nested(struct task *t, unsigned level, unsigned global)
{
    struct pidns *ns = pidns_of(t);
    while (ns->level > level)
        ns = ns->parent;
    return pid_local(ns, global);
}

static void process(struct task *reader, struct pidns *ns, struct task *t, const char *name, bool thread)
{
    static char path[PATHLEN];
    unsigned threads = t->proc->refs ? t->proc->refs : 1;
    uint64_t user = thread ? t->user_ns : t->proc->user_ns;
    uint64_t system = thread ? t->system_ns : t->proc->system_ns;
    struct snapshot *snap = t->proc->mm->space.snapshot;
    if (same(name, "cgroup")) {
        cgroup_path(cgroup_of(t), ((struct cgroupns *)reader->ns->of[NS_CGROUP])->root, path);
        emit("0::%s\n", path);
    } else if (same(name, "loginuid"))
        emit("4294967295"); // unset, no audit support
    else if (same(name, "comm"))
        emit("%s\n", t->comm);
    else if (same(name, "uid_map") || same(name, "gid_map") || same(name, "setgroups"))
        idmap_show(reader, t, name);
    else if (same(name, "oom_score_adj"))
        emit("%s%u\n", t->proc->oom_adjust < 0 ? "-" : "",
             (unsigned)(t->proc->oom_adjust < 0 ? -t->proc->oom_adjust : t->proc->oom_adjust));
    else if (same(name, "limits"))
        limits_proc(t->proc);
    else if (same(name, "cmdline") || same(name, "environ")) {
        if (!snap)
            return;
        bool env = same(name, "environ");
        size_t skip = env ? snap->args : 0, left = env ? snap->env : snap->args;
        for (struct arg_page *p = snap->first; p && left && stream.left; p = p->next) {
            if (skip >= p->used) {
                skip -= p->used;
                continue;
            }
            size_t n = p->used - skip;
            if (n > left)
                n = left;
            bytes(p->data + skip, n);
            left -= n;
            skip = 0;
        }
    } else if (same(name, "auxv")) {
        if (snap)
            bytes(snap->aux, snap->aux_bytes);
    } else {
        if (memory_proc(t, name))
            return;
        struct usage u = memory_usage(t);
        if (same(name, "stat")) {
            emit("%u (%s) %s %u %u %u %u %u", pid_local(ns, t->tid), t->comm, state(t), pid_local(ns, t->proc->ppid),
                 pid_local(ns, t->proc->pgid), pid_local(ns, t->proc->sid),
                 t->proc->ctty ? 1281u : 0u, t->proc->ctty ? pid_local(ns, t->proc->ctty->foreground) : 0u);
            // Fields 18 and 19: priority as Linux shows it, and nice.
            bool rt = t->policy == 1 || t->policy == 2;
            int priority = rt ? -1 - t->rt_priority : 20 + t->nice;
            emit(" 0 0 0 0 0 %l %l 0 0 %s%u %s%u %u 0 %l %l %l", user / 10000000, system / 10000000,
                 priority < 0 ? "-" : "", (unsigned)(priority < 0 ? -priority : priority), t->nice < 0 ? "-" : "",
                 (unsigned)(t->nice < 0 ? -t->nice : t->nice), threads, t->started, u.pages * PAGE_SIZE, u.rss);
            for (int i = 25; i <= 52; i++)
                emit(" %u", i == 39 && t->cpu ? t->cpu->id : i == 40 && rt ? (unsigned)t->rt_priority :
                     i == 41 ? (unsigned)t->policy : 0); // processor, rt_priority, policy
            emit("\n");
        }
        if (same(name, "status")) {
            uint64_t ign = 0, cgt = 0;
            for (int i = 1; i <= 64; i++) {
                if (t->proc->actions[i].handler == 1)
                    ign |= 1UL << (i - 1);
                if (t->proc->actions[i].handler > 1)
                    cgt |= 1UL << (i - 1);
            }
            emit("Name:\t%s\nState:\t%s%s\nTgid:\t%u\nPid:\t%u\nPPid:\t%u\nTracerPid:\t%u\n", t->comm, state(t),
                 t->trace.stop ? " (tracing stop)" : held(t) ? " (stopped)" : "",
                 pid_local(ns, t->proc->pid), pid_local(ns, t->tid), pid_local(ns, t->proc->ppid),
                 t->trace.tracer ? pid_local(ns, t->trace.tracer->proc->pid) : 0);
            emit("Uid:\t%u\t%u\t%u\t%u\nGid:\t%u\t%u\t%u\t%u\n", uid_out(reader, t->uid), uid_out(reader, t->euid),
                 uid_out(reader, t->suid), uid_out(reader, t->fsuid), gid_out(reader, t->gid), gid_out(reader, t->egid),
                 gid_out(reader, t->sgid), gid_out(reader, t->fsgid));
            memory_status(&u);
            emit("Threads:\t%u\n", threads);
            emit("Groups:");
            for (unsigned i = 0; i < t->ngroups; i++) emit(" %u", gid_out(reader, t->supplementary[i]));
            emit("\nNStgid:");
            for (unsigned i = ns->level; i <= pidns_of(t)->level; i++)
                emit("\t%u", nested(t, i, t->proc->pid));
            emit("\nNSpid:");
            for (unsigned i = ns->level; i <= pidns_of(t)->level; i++)
                emit("\t%u", nested(t, i, t->tid));
            emit("\n");
            emit("SigPnd:\t%16x\nShdPnd:\t%16x\nSigBlk:\t%16x\nSigIgn:\t%16x\nSigCgt:\t%16x\n", t->pending,
                 t->proc->pending, t->sigmask, ign, cgt);
            emit("CapInh:\t%16x\nCapPrm:\t%16x\nCapEff:\t%16x\nCapBnd:\t%16x\nCapAmb:\t%16x\nNoNewPrivs:\t%u\n",
                 t->priv.inheritable, t->priv.permitted, t->priv.effective, t->priv.bounding, t->priv.ambient,
                 (unsigned)t->priv.no_new_privs);
            emit("Seccomp:\t%u\nSeccomp_filters:\t%u\n",
                 t->trace.seccomp, filter_count(t));
        }
    }
}

// Five second samples, Q11 approximations to exp(-5 / period).
static uint64_t load[3];
void load_tick(void)
{
    const unsigned decay[] = {1884, 2014, 2037};
    unsigned active = 0;
    for (unsigned i = 0; i < task_end; i++)
        if (processes[i] && *state(processes[i]) == 'R')
            active += 2048;
    for (int i = 0; i < 3; i++)
        load[i] = (load[i] * decay[i] + active * (2048 - decay[i]) + 1024) / 2048;
}

static size_t huge_mapped(void)
{
    size_t blocks = 0;
    for (unsigned i = 0; i < task_end; i++)
        if (processes[i] && processes[i] == processes[i]->proc->head && processes[i]->proc->refs)
            blocks += processes[i]->proc->mm->space.blocks;
    return blocks;
}

static void global(struct task *caller, const char *name)
{
    unsigned running = 0, total = 0;
    for (unsigned i = 0; i < task_end; i++) {
        struct task *t = processes[i];
        if (!t)
            continue;
        total++;
        running += *state(t) == 'R';
    }
    uint64_t now = monotonic_ns() / 10000000;
    uint64_t user = 0, system = 0, idle = 0;
    for (unsigned i = 0; i < cpu_count; i++) {
        user += cpus[i].user_ns / 10000000;
        system += cpus[i].system_ns / 10000000;
        idle += (cpus[i].idle_ns + tick_idle_ns(i)) / 10000000;
    }
    if (same(name, "meminfo")) {
        size_t free = free_page_count() * 4;
        emit("MemTotal: %l kB\nMemFree: %l kB\nMemAvailable: %l kB\nBuffers: 0 kB\nCached: %l "
             "kB\nSwapTotal: %l kB\nSwapFree: %l kB\nShmem: %l kB\nCommitLimit: %l kB\nCommitted_AS: %l "
             "kB\nAnonHugePages: %l kB\nHugepagesize: 2048 kB\n",
             ram_size / 1024, free, free + cache_resident() * 4, (cached_pages + cache_resident()) * 4,
             swap_total() * 4, swap_free() * 4, cached_pages * 4, ram_size / 2048 + swap_total() * 4,
             memory_committed() * 4, huge_mapped() * 2048);
    } else if (same(name, "uptime"))
        emit("%l.%02l %l.%02l\n", now / 100, now % 100, idle / 100, idle % 100);
    else if (same(name, "loadavg")) {
        for (int i = 0; i < 3; i++) {
            uint64_t n = (load[i] * 100 + 1024) / 2048;
            emit("%l.%02l ", n / 100, n % 100);
        }
        emit("%u/%u %u\n", running, total, created_tasks);
    } else if (same(name, "stat")) {
        emit("cpu  %l 0 %l %l 0 0 0 0 0 0\n", user, system, idle);
        for (unsigned i = 0; i < cpu_count; i++)
            emit("cpu%u %l 0 %l %l 0 0 0 0 0 0\n", i, cpus[i].user_ns / 10000000,
                 cpus[i].system_ns / 10000000, (cpus[i].idle_ns + tick_idle_ns(i)) / 10000000);
        emit("btime %l\nprocesses %u\nprocs_running %u\n", realtime_offset() / 1000000000,
             created_tasks, running);
    } else if (same(name, "cpuinfo"))
        for (unsigned i = 0; i < cpu_count; i++)
            cpu_proc(i);
    else if (same(name, "model") || same(name, "compatible"))
        bytes("linux,dummy-virt", sizeof "linux,dummy-virt"); // NUL-terminated, as in a DT
    else if (same(name, "diskstats")) {
        // Linux field order: reads, writes, queue, discards, flushes.
        struct disk_stats *d = &disk_stats;
        if (disk_blocks)
            emit(" %u %u %s %l 0 %l %l %l 0 %l %l %u %l %l 0 0 0 0 %l %l\n", disk_info->major, disk_info->minor,
                 disk_name, d->ios[0], d->sectors[0], d->ns[0] / 1000000, d->ios[1], d->sectors[1], d->ns[1] / 1000000,
                 d->inflight, d->busy_ns / 1000000, (d->ns[0] + d->ns[1] + d->ns[2]) / 1000000, d->ios[2],
                 d->ns[2] / 1000000);
    } else if (same(name, "overcommit_memory"))
        emit("0\n"); // the heuristic, kernel/vm.c
#ifdef CONFIG_LOCKSTAT
    else if (same(name, "lockstat")) {
        uint64_t v[4];
        for (unsigned key = 0; key < LOCK_KEYS; key++)
            if (lockstat_line(key, v))
                emit("%u %l %l %l %l\n", key, v[0], v[1], v[2], v[3]);
    }
#endif
    else if (same(name, "swaps"))
        swap_proc();
    else if (same(name, "vmstat"))
        emit("nr_free_pages %l\npswpin %l\npswpout %l\nthp_fault_alloc %l\n", free_page_count(), swap_stats.in,
             swap_stats.out, huge_stats.filled);
    else if (same(name, "shm"))
        shm_proc(caller);
    else if (same(name, "sem"))
        sem_proc(caller);
    else if (same(name, "msg"))
        msg_proc(caller);
    else if (same(name, "version_signature"))
        emit(PLATFORM_NAME " 0.1 0.1\n");
    else if (same(name, "version"))
        emit("Azura version 0.1 (" PLATFORM_NAME ") " MACHINE_NAME "\n");
    else if (same(name, "hostname"))
        emit("%s\n", uts_of(caller)->node);
    else if (same(name, "domainname"))
        emit("%s\n", uts_of(caller)->domain);
    else if (same(name, "cap_last_cap"))
        emit("%u\n", (unsigned)CAP_LAST);
    else if (same(name, "overflowuid") || same(name, "overflowgid"))
        emit("65534\n");
    else if (same(name, "pid_max"))
        emit("4194304\n");
    else if (same(name, "ngroups_max"))
        emit("64\n");
    else if (!memcmp(name, "max_", 4))
        emit("%u\n", task_limit);
    else if (same(name, "ostype"))
        emit("Azura\n");
    else if (same(name, "osrelease"))
        emit("0.1\n");
    else if (same(name, "cmdline"))
        emit("console=" CONSOLE_NAME "%s%s\n", *command_line ? " " : "", command_line);
    else if (same(name, "filesystems"))
        emit("nodev\ttmpfs\nnodev\tdevtmpfs\nnodev\tproc\nnodev\tsysfs\nnodev\tcgroup2\nnodev\tdevpts\nnodev\tmqueue\nn"
             "odev\tramfs\n\text4\n");
}

// c-ares measures resolv.conf before reading it. Count the bytes of
// the current DHCP configuration without assigning storage to its inode.
size_t file_size(struct dentry *d)
{
    if (cdev_seekable(d->node) && !cdev_of(d->node)->hidden)
        return cdev_of(d->node)->size(cdev_of(d->node));
    if (d->node->show)
        return PAGE_SIZE; // as Linux reports for sysfs attributes
    if (d->node->sb->kind != PROCFS || !same(d->name, "resolv.conf"))
        return d->node->size;
    stream.skip = SIZE_MAX;
    inet_proc(NULL, d->name);
    return SIZE_MAX - stream.skip;
}

long proc_memory(struct task *caller, struct dentry *d, uintptr_t p, size_t len, long *pos, bool write)
{
    struct task *t = proc_task(d->node->pid);
    return t ? proc_mem(caller, t, p, len, pos, write) : 0;
}

long proc_read(struct task *caller, struct dentry *d, uintptr_t dst, size_t len, long *pos)
{
    struct task *t = proc_task(d->node->pid);
    if (d->node->pid && !t)
        return -ESRCH;
    stream = (typeof(stream)){&caller->proc->mm->space, dst, *pos, len, 0, 0};
    if (same(d->name, "mounts") || same(d->name, "mountinfo"))
        proc_mounts(caller, t ? t : caller, d->name);
    else if (!t && same(d->name, "devices"))
        input_proc();
    else if (!t && same(d->name, "unix"))
        unix_proc(caller);
    else if (!t && same(d->parent->name, "net"))
        inet_proc(caller, d->name);
    else if (!t)
        global(caller, d->name);
    else if (same(d->parent->name, "fdinfo")) {
        unsigned fd = d->node->fdnum;
        struct file *f = getfile(t, fd);
        if (!f)
            return -ENOENT;
        emit("pos:\t%l\nflags:\t0%o\n", (uint64_t)f->pos,
             (uint64_t)(f->flags | ((t->proc->cloexec[fd / 64] >> (fd % 64)) & 1 ? CLOEXEC : 0)));
        if (f->pidfd)
            emit("Pid:\t%s%u\n", pidfd_task(f) ? "" : "-", pidfd_task(f) ? pid_local(d->node->sb->info, f->pidfd) : 1);
    } else
        process(caller, d->node->sb->info, t, d->name, same(d->parent->parent->name, "task"));
    *pos += stream.done;
    return stream.err && !stream.done ? stream.err : (long)stream.done;
}

long proc_write(struct task *caller, struct dentry *d, uintptr_t from, size_t len, long *pos)
{
    struct task *t = proc_task(d->node->pid);
    if (!t || !t->proc->refs)
        return -ESRCH;
    if (same(d->name, "oom_score_adj")) {
        char text[8] = {0};
        if (len >= sizeof text)
            return -EINVAL;
        if (copy_from_user(&caller->proc->mm->space, text, from, len))
            return -EFAULT;
        int value = 0;
        for (char *p = text + (*text == '-'); *p >= '0' && *p <= '9'; p++)
            value = value * 10 + *p - '0';
        value = *text == '-' ? -value : value;
        if (value < -1000 || value > 1000)
            return -EINVAL;
        if (value < t->proc->oom_adjust && !capable(caller, CAP_SYS_RESOURCE))
            return -EACCES;
        t->proc->oom_adjust = value;
        return len;
    }
    long n = idmap_write(caller, t, d->name, from, len, *pos);
    if (n > 0)
        *pos += n;
    return n;
}

long stream_read(struct task *t, struct inode *n, uintptr_t dst, size_t len, long *pos)
{
    stream = (typeof(stream)){&t->proc->mm->space, dst, *pos, len, 0, 0};
    n->show(n);
    *pos += stream.done;
    return stream.err && !stream.done ? stream.err : (long)stream.done;
}

size_t stream_capture(struct inode *n, char *out, size_t size)
{
    stream = (typeof(stream)){NULL, (uintptr_t)out, 0, size, 0, 0};
    n->show(n);
    return stream.done;
}

// Linux arm64 sysinfo. Scale the scheduler's Q11 loads to Q16.
int system_info(struct task *t, uintptr_t addr)
{
    struct {
        long uptime;
        unsigned long loads[3], total, free, shared, buffers, swap, swapfree;
        unsigned short procs, pad;
        unsigned long high, highfree;
        unsigned unit;
    } info = {.uptime = (monotonic_ns() + 999999999) / 1000000000,
              .total = ram_size / PAGE_SIZE,
              .free = free_page_count(), .swap = swap_total(),
              .swapfree = swap_free(), .unit = PAGE_SIZE};
    for (int i = 0; i < 3; i++)
        info.loads[i] = load[i] << 5;
    for (unsigned i = 0; i < task_end; i++)
        info.procs += processes[i] != NULL;
    return copy_to_user(&t->proc->mm->space, addr, &info, sizeof info);
}
