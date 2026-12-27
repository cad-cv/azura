// Shared open descriptions and descriptor tables.
#include <kernel/sysno.h>
#include <kernel/driver.h>
#include <kernel/disk.h>
#include <kernel/tty.h>
#include <kernel/unix.h>
#include <kernel/anonfd.h>
#include <kernel/notify.h>
#include <kernel/uring.h>
#include <kernel/mount.h>
#include <kernel/ref.h>

struct file *getfile(struct task *t, int fd)
{
    return (unsigned)fd < t->proc->capacity ? t->proc->files[fd] : fd == LENT ? t->lent : NULL;
}

bool reserve_fd(struct task *t, unsigned fd)
{
    struct process *p = t->proc;
    if (fd < p->capacity)
        return true;
    struct file **table = kmalloc(NFILE * sizeof *table);
    if (!table)
        return false;
    memset(table, 0, NFILE * sizeof *table);
    memcpy(table, p->small, sizeof p->small);
    p->files = table;
    p->capacity = NFILE;
    return true;
}

int bind_fd(struct task *t, int start, struct file *f, bool cloexec)
{
    if (start && (unsigned)start >= t->proc->fd_limit)
        return -EINVAL;
    while ((unsigned)start < t->proc->fd_limit && getfile(t, start))
        start++;
    if ((unsigned)start == t->proc->fd_limit)
        return -EMFILE;
    if (!reserve_fd(t, start))
        return -ENOMEM;
    t->proc->high_count += start >= INLINE_FDS;
    t->proc->files[start] = f;
    ref_get(&f->refs);
    if (cloexec)
        t->proc->cloexec[start / 64] |= 1UL << (start % 64);
    return start;
}

// Count descriptions, including a newly created file before ext_create
// assigns its disk inode. Duplicates and queued rights share the count.
unsigned ext_writers;

static void add(unsigned *count, int delta)
{
    if (cpu_alone())
        *count += delta;
    else
        __atomic_fetch_add(count, delta, __ATOMIC_RELAXED);
}

// Who counts one up as a sharer holds the lock of the inode, so that this and
// a check for programs that run from the file exclude each other.
void files_writer(struct file *f, int delta)
{
    struct inode *n = f->entry ? f->entry->node : NULL;
    unsigned access = f->flags & 3;
    if (!n || !n->sb || TYPE(f->entry) != REG || (f->flags & PATH_ONLY) || (access != 1 && access != 2) ||
        (n->sb->kind != EXT4 && n->sb->kind != TMPFS))
        return;
    add(&n->writers, delta);
    if (n->sb->kind == EXT4)
        files_total(delta);
}

int install(struct task *t, struct dentry *d, unsigned flags)
{
    return install_at(t, NULL, d, flags);
}

int install_at(struct task *t, struct mount *m, struct dentry *d, unsigned flags)
{
    struct file *f = kmalloc(sizeof *f);
    if (!f)
        return -ENOMEM;
    *f = (struct file){.entry = d, .mnt = m, .flags = flags & ~(CLOEXEC | O_CREAT | O_EXCL | O_TRUNC)};
    if (d && d->node->device == SERIAL && !(flags & PATH_ONLY)) {
        f->tty = &console_tty;
        f->edges = &console_tty.edges[0];
        f->tty_generation = console_tty.generation;
    }
    int fd = bind_fd(t, 0, f, flags & CLOEXEC);
    if (fd < 0)
        kfree(f);
    else {
        retain(d);
        mnt_get(m);
        files_writer(f, 1);
    }
    return fd;
}

// Queued rights hold ordinary references. Socket descriptions are embedded
// in their endpoints and freed by unix_collect after dropping dead edges.
void file_put(struct file *f)
{
    if (f->socket) {
        __atomic_fetch_sub(&f->refs, 1, __ATOMIC_RELEASE);
        return;
    }
    if (ref_drop(&f->refs)) {
        locks_close(NULL, f);
        f->refs = 0;
        epoll_close(f);
        if (f->notify)
            notify_close(f);
        if (f->watch)
            pidfd_close(f);
        if (f->opened)
            notify(f->entry, f->flags & 3 ? N_CLOSE_WRITE : N_CLOSE_NOWRITE);
        if (f->uring)
            uring_close(f);
        if (f->tty && f->tty->slave)
            pty_close(f);
        if (f->pipe)
            pipe_release(f);
        if (f->entry && f->entry->node->device == VDA)
            cache_drop();
        files_writer(f, -1);
        if (f->entry && f->entry->node->device == CDEV)
            cdev_close(f);
        if (f->counter)
            kfree(f->counter);
        if (f->ops) {
            f->ops->release(f);
            kfree(f->data);
        }
        release(f->entry);
        mnt_put(f->mnt);
        kfree(f);
    }
}

// Rewound syscalls must not silently follow a reused descriptor, even
// when another fd or an in-flight message keeps its description alive.
static void cancel_io(struct task *owner, int fd)
{
    TASK_EACH(i) {
        struct task *t = processes[i];
        if (t && t->proc == owner->proc && t->saved && !t->cpu && t->sleeping == RETRY &&
            ((int)t->saved->x[0] == fd || (t->saved->x[8] == SYS_splice && (int)t->saved->x[2] == fd))) {
            t->bad_fd = true;
            cancel_wait(t);
            task_ready(t);
        }
    }
}

int close_fd(struct task *t, int fd)
{
    struct file *f = getfile(t, fd);
    if (!f)
        return -EBADF;
    locks_close(t, f);
    t->proc->files[fd] = NULL;
    struct process *p = t->proc;
    p->cloexec[fd / 64] &= ~(1UL << (fd % 64));
    if (fd >= INLINE_FDS && !--p->high_count) {
        memcpy(p->small, p->files, sizeof p->small);
        kfree(p->files);
        p->files = p->small;
        p->capacity = INLINE_FDS;
    }
    bool socket = f->socket != NULL;
    // A single thread has nobody who could be waiting.
    if (p->refs > 1 &&
        ((f->edges && !f->pipe) ||
         (f->entry && (f->entry->node->device == VDA || f->entry->node->device == CDEV || f->entry->node->ext))))
        cancel_io(t, fd);
    file_put(f);
    if (socket)
        unix_collect();
    return 0;
}

// Threads always share one table, forks never do. So UNSHARE has nothing to
// do for a single thread and cannot be granted to one of several.
long close_range(struct task *t, unsigned first, unsigned last, unsigned flags)
{
    if ((flags & ~6u) || first > last)
        return -EINVAL;
    if ((flags & 2) && t->proc->refs > 1)
        return -ENOMEM;
    for (unsigned fd = first; fd <= last && fd < t->proc->capacity; fd++) {
        if (!getfile(t, fd))
            continue;
        if (flags & 4)
            t->proc->cloexec[fd / 64] |= 1UL << (fd % 64);
        else
            close_fd(t, fd);
    }
    return 0;
}

void files_close(struct task *t, bool exec)
{
    if (exec) {
        for (unsigned i = 0; i < t->proc->capacity; i += 64)
            for (uint64_t bits = t->proc->cloexec[i / 64]; bits; bits &= bits - 1)
                close_fd(t, i + __builtin_ctzl(bits));
    } else {
        for (unsigned i = 0; i < t->proc->capacity; i++)
            if (t->proc->files[i])
                close_fd(t, i);
        fs_exit(t->proc);
        release(t->proc->exe);
        mnt_put(t->proc->exemnt);
        t->proc->exe = NULL;
        t->proc->exemnt = NULL;
    }
}

bool files_init(struct task *t, struct task *p)
{
    struct process *q = t->proc;
    q->files = q->small;
    q->capacity = INLINE_FDS;
    q->high_count = 0;
    memset(q->cloexec, 0, sizeof q->cloexec);
    if (!(q->fs = fs_copy(p ? p->proc->fs : NULL)))
        return false;
    if (p) {
        if (!reserve_fd(t, p->proc->capacity - 1)) {
            fs_exit(q);
            return false;
        }
        memcpy(q->cloexec, p->proc->cloexec, sizeof q->cloexec);
        q->high_count = p->proc->high_count;
    }
    t->proc->exemnt = p ? mnt_get(p->proc->exemnt) : NULL;
    if (p)
        t->proc->exe = p->proc->exe;
    retain(t->proc->exe);
    for (unsigned i = 0; i < t->proc->capacity; i++) {
        t->proc->files[i] = p ? p->proc->files[i] : NULL;
        if (t->proc->files[i])
            ref_get(&t->proc->files[i]->refs);
    }
    if (!p) {
        struct dentry *d;
        if (lookup(t, CWD, "/dev/console", true, &d) || install(t, d, 0) < 0 ||
            install(t, d, 1) < 0 || install(t, d, 1) < 0) {
            files_close(t, false);
            return false;
        }
    }
    return true;
}
