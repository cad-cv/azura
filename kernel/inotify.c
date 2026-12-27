// inotify instances. Marks hang off both their instance and their inode
// without holding it, so notify_gone can report the end of an inode.
// notify* queue events, notify_call and notify_read serve system calls.
#include <kernel/sysno.h>
#include <kernel/notify.h>

#define Q_OVERFLOW 0x4000
#define UNMOUNTED 0x2000
#define IGNORED 0x8000
#define ONLYDIR 0x01000000
#define DONT_FOLLOW 0x02000000
#define EXCL_UNLINK 0x04000000
#define MASK_CREATE 0x10000000
#define MASK_ADD 0x20000000
#define ISDIR 0x40000000
#define ONESHOT 0x80000000u
#define ALL 0xfff
#define VALID (ALL | UNMOUNTED | Q_OVERFLOW | IGNORED | ONLYDIR | DONT_FOLLOW | EXCL_UNLINK | \
               MASK_CREATE | MASK_ADD | ISDIR | ONESHOT)
#define MAX_EVENTS 16384
#define MAX_MARKS 65536
#define MAX_INSTANCES 128

struct note {
    struct note *next;
    struct { int wd; unsigned mask, cookie, len; } head; // struct inotify_event
    char name[];
};
struct mark {
    struct mark *next, *peer; // same instance, same inode
    struct notify *owner;
    struct inode *node;
    int wd;
    unsigned mask;
};
struct notify {
    struct notify *next;
    struct edges edges;
    struct wait_queue readers;
    struct note *head, *tail;
    unsigned count, bytes;
    bool overflowed; // lost is queued
    int last;
    struct mark *marks;
    struct note lost; // the overflow record, never short of memory
};
static struct notify *instances;
static unsigned total_marks, total_instances;

static void put(struct notify *q, struct note *n)
{
    n->next = NULL;
    if (q->tail)
        q->tail->next = n;
    else
        q->head = n;
    q->tail = n;
    q->count++;
    q->bytes += sizeof n->head + n->head.len;
    wake_all(&q->readers);
    edge(&q->edges, POLL_IN);
}

static void queue(struct notify *q, int wd, unsigned mask, unsigned cookie, const char *name)
{
    unsigned len = name ? (length(name) + 16) & ~15u : 0;
    struct note *n = q->tail;
    if (n && n->head.wd == wd && n->head.mask == mask && n->head.cookie == cookie &&
        n->head.len == len && (!len || same(n->name, name)))
        return;
    n = q->count < MAX_EVENTS ? kmalloc(sizeof *n + len) : NULL;
    if (!n) {
        if (!q->overflowed) {
            q->overflowed = true;
            q->lost.head.wd = -1;
            q->lost.head.mask = Q_OVERFLOW;
            put(q, &q->lost);
        }
        return;
    }
    n->head.wd = wd;
    n->head.mask = mask;
    n->head.cookie = cookie;
    n->head.len = len;
    if (len) {
        memset(n->name, 0, len);
        memcpy(n->name, name, length(name));
    }
    put(q, n);
}

static void take(struct notify *q)
{
    struct note *n = q->head;
    if (!(q->head = n->next))
        q->tail = NULL;
    q->count--;
    q->bytes -= sizeof n->head + n->head.len;
    if (n == &q->lost)
        q->overflowed = false;
    else
        kfree(n);
}

static void unlink_mark(struct mark *m)
{
    struct mark **p = &m->owner->marks;
    while (*p != m)
        p = &(*p)->next;
    *p = m->next;
    for (p = &m->node->marks; *p != m;)
        p = &(*p)->peer;
    *p = m->peer;
    total_marks--;
    kfree(m);
}

static void finish(struct mark *m)
{
    queue(m->owner, m->wd, IGNORED, 0, NULL);
    unlink_mark(m);
}

static void send(struct inode *n, unsigned mask, unsigned cookie, struct dentry *child)
{
    for (struct mark *m = n->marks, *peer; m; m = peer) {
        peer = m->peer;
        if (!(m->mask & mask & ALL) || (child && child->removed && (m->mask & EXCL_UNLINK) &&
                                        !(mask & (N_DELETE | N_MOVED_FROM))))
            continue;
        queue(m->owner, m->wd, mask, cookie, child ? child->name : NULL);
        if (m->mask & ONESHOT)
            finish(m);
    }
}

void notify_inode(struct inode *n, unsigned mask)
{
    if (n->marks)
        send(n, mask | ((n->mode & 0170000) == DIR && !(mask & (N_MOVE_SELF | N_DELETE_SELF)) ? ISDIR : 0),
             0, NULL);
}

void notify_entry(struct dentry *d, unsigned mask, unsigned cookie)
{
    if (d->parent && d->parent->node->marks)
        send(d->parent->node, mask | (TYPE(d) == DIR ? ISDIR : 0), cookie, d);
}

bool notify_active(void)
{
    return total_marks;
}

void notify(struct dentry *d, unsigned mask)
{
    if (!d || !total_marks)
        return;
    notify_entry(d, mask, 0);
    notify_inode(d->node, mask);
}

void notify_gone(struct inode *n)
{
    if (n->marks)
        notify_inode(n, N_DELETE_SELF);
    while (n->marks)
        finish(n->marks);
}

void notify_unmount(struct superblock *sb)
{
    for (struct notify *q = instances; q; q = q->next)
        for (struct mark *m = q->marks, *next; m; m = next) {
            next = m->next;
            if (m->node->sb != sb)
                continue;
            queue(q, m->wd, UNMOUNTED, 0, NULL);
            finish(m);
        }
}

unsigned notify_cookie(void)
{
    static unsigned serial;
    return ++serial ? serial : ++serial;
}

static long create_instance(struct task *t, unsigned flags)
{
    if (flags & ~(CLOEXEC | NONBLOCK))
        return -EINVAL;
    if (total_instances == MAX_INSTANCES)
        return -EMFILE;
    int fd = install(t, NULL, flags);
    if (fd < 0)
        return fd;
    struct notify *q = kmalloc(sizeof *q);
    if (!q) {
        close_fd(t, fd);
        return -ENOMEM;
    }
    memset(q, 0, sizeof *q);
    q->next = instances;
    instances = q;
    total_instances++;
    struct file *f = getfile(t, fd);
    f->notify = q;
    f->edges = &q->edges;
    return fd;
}

static long add(struct task *t, struct notify *q, struct dentry *d, unsigned mask)
{
    struct mark *m = q->marks;
    while (m && m->node != d->node)
        m = m->next;
    if (m) {
        if (mask & MASK_CREATE)
            return -EEXIST;
        unsigned keep = mask & (ALL | EXCL_UNLINK | ONESHOT);
        m->mask = mask & MASK_ADD ? m->mask | keep : keep;
        return m->wd;
    }
    if (total_marks == MAX_MARKS)
        return -ENOSPC;
    if (!(m = kmalloc(sizeof *m)))
        return -ENOMEM;
    *m = (struct mark){.next = q->marks, .peer = d->node->marks, .owner = q, .node = d->node,
                       .wd = ++q->last, .mask = mask & (ALL | EXCL_UNLINK | ONESHOT)};
    q->marks = d->node->marks = m;
    total_marks++;
    (void)t;
    return m->wd;
}

long notify_call(struct task *t, uint64_t *a)
{
    static char path[PATHLEN];
    if (a[8] == SYS_inotify_init1)
        return create_instance(t, a[0]);
    unsigned mask = a[2];
    if (a[8] == SYS_inotify_add_watch && !(mask & VALID))
        return -EINVAL;
    struct file *f = getfile(t, a[0]);
    if (!f || (f->flags & PATH_ONLY))
        return -EBADF;
    if (a[8] == SYS_inotify_add_watch && (mask & MASK_ADD) && (mask & MASK_CREATE))
        return -EINVAL;
    if (!f->notify)
        return -EINVAL;
    if (a[8] == SYS_inotify_rm_watch) {
        for (struct mark *m = f->notify->marks; m; m = m->next)
            if (m->wd == (int)a[1]) {
                finish(m);
                return 0;
            }
        return -EINVAL;
    }
    struct dentry *d;
    int err = user_path(t, a[1], path);
    if (!err)
        err = lookup(t, CWD, path, !(mask & DONT_FOLLOW), &d);
    if (err)
        return err;
    if ((mask & ONLYDIR) && TYPE(d) != DIR)
        return -ENOTDIR;
    if (!fs_access(t, d->node, 4))
        return -EACCES;
    // Synthetic inodes live only as long as one lookup.
    if (d->node->sb->kind == PROCFS)
        return -ENOSPC;
    return add(t, f->notify, d, mask);
}

int notify_events(struct file *f) { return f->notify->head ? POLL_IN : 0; }
int notify_bytes(struct file *f) { return f->notify->bytes; }

long notify_read(struct task *t, struct file *f, uint64_t *a)
{
    struct notify *q = f->notify;
    struct space *s = &t->proc->mm->space;
    if (a[8] == SYS_write || a[8] == SYS_writev)
        return -EBADF;
    uintptr_t to[2] = {a[1], a[2]};
    if (a[8] == SYS_readv) { // One segment at a time, a short count is allowed.
        if (a[2] > 1024)
            return -EINVAL;
        if (!a[2])
            return 0;
        if (stable_from_user(t, to, a[1], sizeof to))
            return -EFAULT;
    } else if (a[8] != SYS_read)
        return a[8] == SYS_getdents64                                             ? -ENOTDIR
               : a[8] == SYS_lseek || a[8] == SYS_pread64 || a[8] == SYS_pwrite64 ? -ESPIPE
                                                                                  : -EINVAL;
    if (!q->head) {
        if (f->flags & NONBLOCK)
            return -EAGAIN;
        sleep_on(t, &q->readers, 0);
        return 0;
    }
    size_t done = 0;
    while (q->head) {
        size_t len = sizeof q->head->head + q->head->head.len;
        if (len > to[1] - done)
            return done ? (long)done : -EINVAL;
        if (copy_to_user(s, to[0] + done, &q->head->head, len))
            return done ? (long)done : -EFAULT;
        take(q);
        done += len;
    }
    return done;
}

void notify_close(struct file *f)
{
    struct notify *q = f->notify, **p = &instances;
    while (*p != q)
        p = &(*p)->next;
    *p = q->next;
    while (q->marks)
        unlink_mark(q->marks);
    while (q->head)
        take(q);
    kfree(q);
    total_instances--;
}
