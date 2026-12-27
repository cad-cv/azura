// Shared socket data path. Queued messages own payload, sender address,
// credentials and SCM_RIGHTS.
#include <kernel/sysno.h>
#include <kernel/unix.h>
#include <kernel/net.h>
#include <kernel/signal.h>

// Scratch lives only within one IRQ-masked SVC, never across sleep.
static struct vector vec[1024];

struct io {
    struct task *t;
    struct local *s;
    struct msg h;
    uintptr_t header, addrlen;
    size_t total, index, offset;
    unsigned flags;
    struct local *full; // datagram target without room
    bool kernel; // vec points at kernel memory
};

static int vectors(struct io *io, uint64_t *a)
{
    struct msg *h = &io->h;
    if (a[8] >= SYS_sendmsg) {
        io->header = a[1];
        io->flags = a[2];
        if (stable_from_user(io->t, h, a[1], sizeof *h))
            return -EFAULT;
        h->flags = 0;
    } else if (a[8] == SYS_readv || a[8] == SYS_writev) {
        h->iov = a[1];
        h->count = a[2];
    } else {
        if (a[8] >= SYS_sendto) {
            io->flags = a[3];
            h->name = a[4];
            if (a[8] == SYS_recvfrom)
                io->addrlen = a[5];
            else
                h->namelen = a[5];
        }
        vec[0] = (struct vector){a[1], a[2]};
        io->total = a[2];
        return io->total > INT64_MAX ? -EINVAL : 0;
    }
    if (h->count > 1024)
        return io->header ? -EMSGSIZE : -EINVAL;
    if (h->count && stable_from_user(io->t, vec, h->iov, h->count * sizeof *vec))
        return -EFAULT;
    for (size_t i = 0; i < h->count; i++) {
        if (vec[i].len > INT64_MAX - io->total)
            return -EINVAL;
        io->total += vec[i].len;
    }
    return 0;
}

static int transfer(struct io *io, char *data, size_t n, bool send)
{
    struct space *mm = &io->t->proc->mm->space;
    while (n) {
        while (io->offset >= vec[io->index].len)
            io->offset -= vec[io->index++].len;
        struct vector v = vec[io->index];
        size_t part = v.len - io->offset;
        if (part > n)
            part = n;
        uintptr_t addr = v.base + io->offset;
        if (io->kernel)
            send ? memcpy(data, (void *)addr, part) : memcpy((void *)addr, data, part);
        else if (addr < v.base ||
            (send ? copy_from_user(mm, data, addr, part) : copy_to_user(mm, addr, data, part)))
            return -EFAULT;
        io->offset += part;
        data += part;
        n -= part;
    }
    return 0;
}

static long block(struct io *io, size_t done)
{
    if (io->flags & DONTWAIT)
        return done ? (long)done : -EAGAIN;
    io->t->progress = done;
    sleep_on_files(io->t, &io->s->file, io->full ? &io->full->file : NULL);
    return 0;
}

static long send(struct io *io)
{
    struct task *t = io->t;
    struct local *s = io->s, *p = partner(s);
    bool stream = s->type == STREAM, linked = paired(s);
    if (s->inet) {
        static char data[65536];
        size_t n = io->total;
        if (!stream && n > (net_dual || s->type == 3 ? 65507 : 1472))
            return -EMSGSIZE;
        if (stream && n > sizeof data)
            n = sizeof data;
        if (transfer(io, data, n, true))
            return -EFAULT;
        long result = inet_send(t, s, &io->h, data, n);
        if (result == -EPIPE && stream && !(io->flags & NOSIGNAL))
            signal_direct(t, (struct siginfo){.signo = 13, .pid = t->proc->pid});
        return result == -EAGAIN ? block(io, 0) : result;
    }
    if (s->netlink) {
        static char data[8192];
        int err = io->h.namelen && !s->uevent ? netlink_peer(t, io->h.name, io->h.namelen, NULL, NULL) : 0;
        if (err)
            return err;
        if (io->total > sizeof data)
            return -EMSGSIZE;
        if (transfer(io, data, io->total, true))
            return -EFAULT;
        netlink_port(t, s);
        return s->uevent ? uevent_send(t, s, &io->h, data, io->total) : netlink_send(t, s, data, io->total);
    }
    if (io->h.namelen && s->type != SEQPACKET) {
        if (stream)
            return s->link ? -EISCONN : -EOPNOTSUPP;
        int err = unix_target(t, s, io->h.name, io->h.namelen, &p);
        if (err)
            return err;
    }
    if (linked && !s->link)
        return -ENOTCONN;
    if (s->wr || (linked && (!p || p->rd))) {
        if (stream && !(io->flags & NOSIGNAL))
            signal_direct(t, (struct siginfo){.signo = 13, .pid = t->proc->pid});
        return -EPIPE;
    }
    if (!p) {
        if (!s->destination)
            return -ENOTCONN;
        s->destination = 0;
        return -ECONNREFUSED;
    }
    if (!stream && p->destination && p->destination != s->ino)
        return -EPERM;
    if (p->rd)
        return -EPIPE;
    if (!stream && s->passcred && !s->bound) {
        int err = autobind(s);
        if (err)
            return err;
    }
    size_t n = io->total;
    if (stream && !n)
        return 0;
    if (!stream && n > UNIX_CAP)
        return -EMSGSIZE;
    size_t space = UNIX_CAP - p->used;
    if (!unix_room(p) || (!stream && n > space)) {
        io->full = linked ? NULL : p; // a partner raises our own edge
        return block(io, 0);
    }
    if (n > space)
        n = space;
    struct message *m = kmalloc(sizeof *m + n);
    if (!m)
        return -ENOMEM;
    *m = (struct message){.refs = 1, .size = n, .sender = {t->proc->pid, t->uid, t->gid}, .name = s->name};
    int err = transfer(io, m->data, n, true);
    if (!err && io->h.space)
        err = import_rights(t, &io->h, m);
    if (err) {
        message_put(m);
        return err;
    }
    if (p->tail)
        p->tail->next = m;
    else
        p->head = m;
    p->tail = m;
    p->used += n;
    p->packets++;
    unix_edge(p, POLL_IN);
    return n;
}

static int receive_meta(struct io *io, struct message *m)
{
    struct msg *h = &io->h;
    struct task *t = io->t;
    struct space *mm = &t->proc->mm->space;
    struct name *name = &m->name;
    unsigned len = name->len > 2 ? name->len : 0;
    if (h->name && !io->header) {
        struct name src = *name;
        src.len = len;
        return export_name(t, &src, h->name, io->addrlen);
    }
    if (!io->header)
        return 0;
    if (h->name && len &&
        copy_to_user(mm, h->name, &name->addr, len < h->namelen ? len : h->namelen))
        return -EFAULT;
    h->namelen = h->name ? len : 0;
    unsigned last = 0;
    int count = export_control(t, h, m, io->s->passcred, &last);
    if (count < 0 || stable_to_user(t, io->header, h, sizeof *h))
        return -EFAULT;
    if (count && !reserve_fd(t, last))
        return -ENOMEM;
    for (int i = 0; i < count; i++)
        bind_fd(t, 0, m->rights->files[i], io->flags & CMSG_CLOEXEC);
    return 0;
}

static void consume(struct local *s, struct message *m, unsigned n)
{
    bool collect = m->rights != NULL, full = !unix_room(s);
    drop_rights(m->rights);
    m->rights = NULL;
    m->offset += n;
    s->used -= n;
    if (s->inet && s->type == STREAM)
        inet_credit(s, n);
    if (m->offset == m->size) {
        if (!(s->head = m->next))
            s->tail = NULL;
        s->packets--;
        message_put(m);
    }
    if (paired(s) && !s->inet)
        unix_edge(partner(s), POLL_OUT);
    else if (!s->inet) {
        edges_wake(&s->edges); // senders sleep on their target
        for (struct local *p = full ? locals : NULL; p; p = p->next)
            if (p->destination == s->ino)
                unix_edge(p, POLL_OUT);
    }
    if (collect)
        unix_collect();
}

// Never waits. The entry carries the payload the ICMP error quoted.
static long receive_error(struct io *io)
{
    struct message *m = inet_errqueue(io->s);
    if (!m)
        return -EAGAIN;
    size_t n = m->size - m->offset;
    io->h.flags = ERRQUEUE;
    if (n > io->total) {
        n = io->total;
        io->h.flags |= TRUNC;
    }
    long r = transfer(io, m->data + m->offset, n, false) ? -EFAULT : receive_meta(io, m);
    message_put(m);
    return r ? r : (long)n;
}

static long receive(struct io *io)
{
    struct local *s = io->s;
    if (s->inet && io->flags & ERRQUEUE)
        return receive_error(io);
    if (s->inet && s->type != STREAM && s->error) {
        int err = s->error;
        s->error = 0;
        return -err;
    }
    bool stream = s->type == STREAM, peek = io->flags & PEEK;
    if (paired(s) && !s->link && !s->inet)
        return stream ? -EINVAL : -ENOTCONN;
    if (s->inet && stream && !s->peer.len && !s->error)
        return -ENOTCONN;
    size_t done = io->t->progress;
    if (stream && done >= io->total)
        return done;
    struct local *p = partner(s);
    bool eof = s->rd || (paired(s) && (s->inet ? inet_eof(s) : (!p || p->wr)));
    bool wait = stream && (io->flags & WAITALL) && !(io->flags & DONTWAIT);
    if (peek && wait && !eof && !s->error && io->total > s->used && unix_room(s) &&
        (!s->inet || (s->used < 65535 && s->used < (unsigned)s->rcvbuf)))
        return block(io, 0);
    struct message *m = s->head;
    if (!m) {
        if (s->error && !done) {
            int err = s->error;
            s->error = 0;
            return -err;
        }
        return eof ? (long)done : block(io, done);
    }
    io->offset = done;
    bool first = true;
    int sender = m->sender.pid;
    while (m) {
        if (!first && (m->rights || (s->passcred && m->sender.pid != sender)))
            break;
        size_t available = m->size - m->offset, n = io->total - done;
        if (n > available)
            n = available;
        if (!stream && n < available)
            io->h.flags |= TRUNC;
        if (transfer(io, (m->owner ? m->payload : m->data) + m->offset, n, false)) {
            if (done && wait && !peek && !io->kernel && io->t->saved->x[8] != SYS_recvmmsg && copy_later(io->t, done))
                return REPLAY;
            return done ? (long)done : -EFAULT;
        }
        if (first) {
            int err = receive_meta(io, m);
            if (err)
                return done ? (long)done : err;
        }
        first = false;
        done += n;
        bool rights = m->rights != NULL;
        // Keep the receive reference until after a possible dequeue.
        m->refs++;
        if (!peek)
            consume(s, m, stream ? n : available);
        struct message *next = m->next;
        message_put(m);
        if (!stream)
            return io->flags & TRUNC ? available : n;
        if (done == io->total || rights)
            return done;
        m = next;
    }
    if (!m && wait && !peek && !eof && !s->error && !s->passcred)
        return block(io, done);
    return done;
}

long unix_io(struct task *t, struct file *f, uint64_t *a)
{
    struct io io = {.t = t, .s = f->socket};
    int err = vectors(&io, a);
    if (err)
        return err;
    if (!io.total && (a[8] == SYS_read || a[8] == SYS_readv))
        return 0;
    if (f->flags & NONBLOCK)
        io.flags |= DONTWAIT;
    if (io.flags & 1)
        return -EOPNOTSUPP;
    return a[8] == SYS_write || a[8] == SYS_writev || a[8] == SYS_sendto || a[8] == SYS_sendmsg ? send(&io)
                                                                                                : receive(&io);
}

// Never blocks. Callers wait for the descriptor after EAGAIN.
long unix_kernel_io(struct task *t, struct file *f, void *data, size_t n, bool out)
{
    struct io io = {.t = t, .s = f->socket, .total = n, .flags = DONTWAIT, .kernel = true};
    vec[0] = (struct vector){(uintptr_t)data, n};
    return out ? send(&io) : receive(&io);
}
