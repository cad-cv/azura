// AF_UNIX creation, address namespaces and connection setup.
#include <kernel/sysno.h>
#include <kernel/disk.h>
#include <kernel/unix.h>
#include <kernel/mount.h>
#include <kernel/net.h>
#include <kernel/notify.h>

struct local *locals;

struct local *socket_alloc(struct netns *net, unsigned type, unsigned flags)
{
    static unsigned serial;
    struct local *s = kmalloc(sizeof *s);
    if (s) {
        *s = (struct local){.file = {.socket = s, .edges = &s->edges, .flags = 2 | (flags & NONBLOCK)},
                            .ino = ++serial,
                            .type = type,
                            .next = locals,
                            .sndbuf = UNIX_CAP,
                            .rcvbuf = UNIX_CAP,
                            .name = {{1, {0}}, 2},
                            .peercred = {0, -1, -1}};
        locals = s;
        s->net = net;
        ns_get(&net->ns);
    }
    return s;
}

struct local *partner(struct local *s)
{
    if (s->link)
        return s->link->end[1 - s->side];
    if (s->destination)
        for (struct local *p = locals; p; p = p->next)
            if (p->ino == s->destination)
                return p;
    return NULL;
}

static int join(struct local *a, struct local *b, struct cred caller)
{
    if (paired(a)) {
        struct connection *link = kmalloc(sizeof *link);
        if (!link)
            return -ENOMEM;
        *link = (struct connection){2, {a, b}};
        a->link = b->link = link;
        b->side = 1;
    } else {
        a->destination = b->ino;
        b->destination = a->ino;
    }
    a->peer = b->name;
    b->peer = a->name;
    a->peercred = b->owner;
    b->peercred = caller;
    return 0;
}

static int create_socket(struct task *t, uint64_t *a)
{
    unsigned flags = a[1], type = flags & 15;
    bool inet = (a[0] == 2 || (a[0] == 10 && net_dual)) && a[8] == SYS_socket;
    bool netlink = (int)a[0] == 16 && a[8] == SYS_socket;
    if (a[0] == 10 && inet && net_of(t)->slot)
        return -EAFNOSUPPORT; // no IPv6 in other namespaces
    if (inet && !net_active)
        return net_dual ? -ENODEV : -EAFNOSUPPORT;
    if ((int)a[0] != 1 && !inet && !netlink)
        return -EAFNOSUPPORT;
    if (flags & ~(15 | NONBLOCK | CLOEXEC))
        return -EINVAL;
    if ((type != STREAM || netlink) && type != DGRAM && !((inet || netlink) && type == 3) &&
        (type != SEQPACKET || inet || netlink))
        return -ESOCKTNOSUPPORT;
    if (inet && type == 3 && !net_capable(t, CAP_NET_RAW))
        return -EPERM;
    if (netlink ? (int)a[2] != 0 && (int)a[2] != 15 : !inet && (int)a[2] && (int)a[2] != 1)
        return -EPROTONOSUPPORT;
    int fd[2], err = -ENOMEM;
    struct local *s[2];
    int i = 0;
    for (; i < (a[8] == SYS_socket ? 1 : 2); i++) {
        s[i] = socket_alloc(net_of(t), type, flags);
        if (!s[i])
            goto fail;
        s[i]->netlink = netlink;
        s[i]->uevent = netlink && (int)a[2] == 15;
        if (inet && (err = inet_create(s[i], a[2], a[0] == 10)))
            goto fail;
        s[i]->owner = identity(t);
        fd[i] = bind_fd(t, 0, &s[i]->file, flags & CLOEXEC);
        if (fd[i] < 0) {
            err = fd[i];
            goto fail;
        }
    }
    if (i == 1)
        return fd[0];
    err = join(s[0], s[1], identity(t));
    if (!err)
        err = copy_to_user(&t->proc->mm->space, a[3], fd, sizeof fd);
    if (!err)
        return 0;
fail:
    while (i)
        close_fd(t, fd[--i]);
    unix_collect();
    return err;
}

static int import_name(struct task *t, struct name *n, uintptr_t p, unsigned len)
{
    if (len < 2 || len > 110)
        return -EINVAL;
    if (stable_from_user(t, &n->addr, p, len))
        return -EFAULT;
    n->len = len;
    if (len > 2 && n->addr.path[0]) {
        n->addr.path[len - 2] = 0;
        n->len = 3 + length(n->addr.path);
    }
    return 0;
}

int export_name(struct task *t, struct name *n, uintptr_t p, uintptr_t addrlen)
{
    struct space *mm = &t->proc->mm->space;
    int len;
    if (copy_from_user(mm, &len, addrlen, 4))
        return -EFAULT;
    if (len < 0)
        return -EINVAL;
    if ((unsigned)len > n->len)
        len = n->len;
    if (len && copy_to_user(mm, p, &n->addr, len))
        return -EFAULT;
    return copy_to_user(mm, addrlen, &n->len, 4);
}

static struct local *abstract(struct netns *net, unsigned type, struct name *n)
{
    for (struct local *p = locals; p; p = p->next) {
        if (p->net != net || p->inet || !p->bound || p->type != type || p->name.len != n->len)
            continue;
        unsigned i = 0;
        while (i < n->len - 2 && n->addr.path[i] == p->name.addr.path[i])
            i++;
        if (i == n->len - 2)
            return p;
    }
    return NULL;
}

int autobind(struct local *s)
{
    static unsigned seq;
    struct name n = {.addr.family = 1, .len = 8};
    for (unsigned i = 0; i < (1 << 20); i++) {
        unsigned id = ++seq;
        for (int j = 5; j; j--, id >>= 4)
            n.addr.path[j] = "0123456789abcdef"[id & 15];
        if (!abstract(s->net, s->type, &n)) {
            s->name = n;
            s->bound = true;
            return 0;
        }
    }
    return -ENOSPC;
}

static int bind_name(struct task *t, struct local *s, uintptr_t p, unsigned len)
{
    struct name n = {0};
    int err = import_name(t, &n, p, len);
    if (err)
        return err;
    if (n.addr.family != 1 || s->bound || s->name.len > 2)
        return -EINVAL;
    if (len == 2)
        return autobind(s);
    if (n.addr.path[0]) {
        struct lookup r;
        err = resolve(t, CWD, n.addr.path, false, &r);
        if (!err)
            return -EADDRINUSE;
        if (err != -ENOENT || !r.parent || r.trailing)
            return err;
        if (!writable(r.parent->node) || mnt_readonly(r.mnt))
            return -EROFS;
        if (!fs_access(t, r.parent->node, 2))
            return -EACCES;
        s->path = create(r.parent, r.name, SOCK | fs_mode(t, r.parent->node, 0777), NULL);
        if (!s->path)
            return -ENOMEM;
        err = fs_owner(t, s->path);
        if (!err && s->path->node->sb->kind == EXT4)
            err = ext_create(s->path, NULL);
        if (err) {
            detach(s->path);
            release(s->path);
            s->path = NULL;
            return err;
        }
        retain(s->path);
        notify_entry(s->path, N_CREATE, 0);
    } else if (abstract(s->net, s->type, &n))
        return -EADDRINUSE;
    s->name = n;
    s->bound = true;
    return 0;
}

int unix_target(struct task *t, struct local *s, uintptr_t p, unsigned len, struct local **out)
{
    struct name n = {0};
    int err = import_name(t, &n, p, len);
    if (err)
        return err;
    if (!n.addr.family && s->type == DGRAM) {
        *out = NULL;
        return 0;
    }
    if (len <= 2 || n.addr.family != 1)
        return -EINVAL;
    if (s->passcred && !s->bound && (err = autobind(s)))
        return err;
    if (n.addr.path[0]) {
        struct dentry *d;
        err = lookup(t, CWD, n.addr.path, true, &d);
        if (err)
            return err;
        if (!fs_access(t, d->node, 2))
            return -EACCES;
        for (struct local *q = locals; q; q = q->next)
            if (q->path && q->path->node == d->node) {
                *out = q;
                return q->type == s->type ? 0 : -EPROTOTYPE;
            }
        return -ECONNREFUSED;
    }
    *out = abstract(s->net, s->type, &n);
    return *out ? 0 : -ECONNREFUSED;
}

static int connect(struct task *t, struct local *s, uint64_t *a)
{
    if (s->link)
        return -EISCONN;
    if (s->listening)
        return -EINVAL;
    struct local *p;
    int err = unix_target(t, s, a[1], a[2], &p);
    if (err)
        return err;
    if (s->type == DGRAM) {
        if (p && p->destination && p->destination != s->ino)
            return -EPERM;
        s->destination = p ? p->ino : 0;
        if (p)
            s->peer = p->name;
        unix_edge(s, POLL_OUT);
        return 0;
    }
    if (!p->listening || p->rd || p->pending >= p->backlog)
        return -ECONNREFUSED;
    struct local *child = socket_alloc(s->net, s->type, 0);
    if (!child)
        return -ENOMEM;
    child->owner = p->owner;
    child->name = p->name;
    child->passcred = p->passcred;
    err = join(s, child, identity(t));
    if (err) {
        unix_collect();
        return err;
    }
    child->queued = true;
    child->file.refs++; // listener owns the initial reference
    if (p->last)
        p->last->sibling = child;
    else
        p->first = child;
    p->last = child;
    p->pending++;
    unix_edge(p, POLL_IN);
    return 0;
}

static int accept(struct task *t, struct local *s, uint64_t *a)
{
    unsigned flags = a[8] == SYS_accept4 ? a[3] : 0;
    if (!paired(s))
        return -EOPNOTSUPP;
    if (!s->listening || flags & ~(NONBLOCK | CLOEXEC))
        return -EINVAL;
    struct local *p = s->first;
    if (!p) {
        if (s->rd)
            return -EINVAL;
        if (s->file.flags & NONBLOCK)
            return -EAGAIN;
        sleep_on_files(t, &s->file, NULL);
        return 0;
    }
    if (a[1]) {
        struct local *client = partner(p);
        int err = export_name(t, client ? &client->name : &p->peer, a[1], a[2]);
        if (err)
            return err;
    }
    int fd = bind_fd(t, 0, &p->file, flags & CLOEXEC);
    if (fd < 0)
        return fd;
    p->file.flags |= flags & NONBLOCK;
    p->file.refs--;
    p->queued = false;
    if (!(s->first = p->sibling))
        s->last = NULL;
    p->sibling = NULL;
    s->pending--;
    return fd;
}

long unix_call(struct task *t, uint64_t *a)
{
    if (a[8] <= SYS_socketpair)
        return create_socket(t, a);
    struct file *f = getfile(t, a[0]);
    if (!f || !f->socket)
        return f ? -ENOTSOCK : -EBADF;
    struct local *s = f->socket;
    if (a[8] == SYS_recvmmsg || a[8] == SYS_sendmmsg)
        return batch_call(t, f, a);
    if (s->inet && a[8] != SYS_accept && a[8] != SYS_accept4)
        return inet_call(t, s, a);
    if (s->netlink && (a[8] <= SYS_getpeername || a[8] == SYS_shutdown || a[8] == SYS_accept4))
        return netlink_call(t, s, a);
    switch (a[8]) {
    case SYS_bind:
        return bind_name(t, s, a[1], a[2]);
    case SYS_listen:
        if (!paired(s))
            return -EOPNOTSUPP;
        if (!s->bound || s->link)
            return -EINVAL;
        s->listening = true;
        s->backlog = (unsigned)a[1] > 4096 ? 4096 : a[1] ? (unsigned)a[1] : 1;
        s->owner = identity(t);
        return 0;
    case SYS_accept:
    case SYS_accept4:
        return accept(t, s, a);
    case SYS_connect:
        return connect(t, s, a);
    case SYS_getsockname:
        return export_name(t, &s->name, a[1], a[2]);
    case SYS_getpeername: {
        if (!s->link && !s->destination)
            return -ENOTCONN;
        struct local *p = partner(s);
        return export_name(t, p ? &p->name : &s->peer, a[1], a[2]);
    }
    case SYS_setsockopt:
    case SYS_getsockopt:
        return unix_option(t, s, a);
    case SYS_shutdown:
        return unix_shutdown(s, a[1]);
    default:
        return unix_io(t, f, a);
    }
}
