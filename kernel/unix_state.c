// Local socket lifecycle and readiness. unix_collect traces queued rights
// from live descriptions, including children awaiting accept.
#include <kernel/sysno.h>
#include <kernel/unix.h>
#include <kernel/net.h>

void unix_edge(struct local *s, unsigned events)
{
    if (s)
        edge(&s->edges, events);
}

void message_put(struct message *m)
{
    if (!--m->refs) {
        drop_rights(m->rights);
        if (m->owner)
            inet_unpin(m);
        kfree(m);
    }
}

static void mark(struct local *s, struct local **work)
{
    if (s && !s->live) {
        s->live = true;
        s->work = *work;
        *work = s;
    }
}

// No recursion or allocation during teardown. A stream link does not
// own its endpoints. File table slots are roots, queued references edges.
void unix_collect(void)
{
    struct local *work = NULL;
    for (struct local *s = locals; s; s = s->next) {
        s->live = false;
        if (s->file.refs > s->flying + s->queued)
            mark(s, &work);
    }
    while (work) {
        struct local *s = work;
        work = s->work;
        for (struct local *p = s->first; p; p = p->sibling)
            mark(p, &work);
        for (struct message *m = s->head; m; m = m->next)
            if (m->rights)
                for (unsigned i = 0; i < m->rights->count; i++)
                    mark(m->rights->files[i]->socket, &work);
    }
    // Drop every dead edge before freeing any of its targets.
    for (struct local *s = locals; s; s = s->next) {
        if (s->live)
            continue;
        if (s->inet)
            inet_release(s);
        if (s->link) {
            struct local *p = partner(s);
            if (p) {
                p->peer = s->name;
                unix_edge(p, POLL_ALL);
                if (s->queued || s->used)
                    p->error = 104;
            }
            s->link->end[s->side] = NULL;
            if (!--s->link->refs)
                kfree(s->link);
        }
        for (struct local *p = s->first; p; p = p->sibling)
            p->file.refs--;
        while (s->head) {
            struct message *m = s->head;
            s->head = m->next;
            message_put(m);
        }
    }
    for (struct local **p = &locals; *p;) {
        struct local *s = *p;
        if (s->live) {
            p = &s->next;
            continue;
        }
        if (s->file.refs)
            __builtin_trap();
        *p = s->next;
        if (s->type == DGRAM && s->bound)
            for (struct local *q = locals; q; q = q->next)
                if (q->destination == s->ino) {
                    q->peer = s->name;
                    unix_edge(q, POLL_ALL);
                }
        epoll_close(&s->file);
        release(s->path);
        ns_put(&s->net->ns);
        kfree(s);
    }
}

bool unix_room(struct local *s)
{
    return s->packets < (s->type == DGRAM ? 10u : 1024u) && s->used < UNIX_CAP;
}

int unix_events(struct local *s)
{
    if (s->inet)
        return inet_events(s);
    if (s->listening) {
        int mask = s->pending ? 1 : 0;
        if (s->rd)
            mask |= 1 | RDHUP | (s->wr ? 16 : 0);
        return mask;
    }
    struct local *p = partner(s);
    int mask = (s->head ? 1 : 0) | (s->error ? 8 : 0);
    bool gone = paired(s) && !p;
    bool eof = s->rd || (paired(s) && s->link && (!p || p->wr));
    bool shut = s->wr || (paired(s) && p && p->rd);
    if (gone || (eof && shut))
        mask |= 16;
    if (eof)
        mask |= 1 | RDHUP;
    if (shut || !p || p->rd || unix_room(p))
        mask |= 4;
    return mask;
}

int unix_shutdown(struct local *s, unsigned how)
{
    if (how > 2)
        return -EINVAL;
    if (how != 1)
        s->rd = true;
    if (how != 0)
        s->wr = true;
    unix_edge(s, POLL_ALL);
    unix_edge(partner(s), POLL_ALL);
    return 0;
}

int unix_ioctl(struct task *t, struct file *f, uint64_t *a)
{
    struct local *s = f->socket;
    // Interface queries work on any socket. musl if_nametoindex uses AF_UNIX.
    if ((net_active || net_of(t)->slot) && (a[1] >> 8) == 0x89)
        return inet_ioctl(t, a);
    struct space *mm = &t->proc->mm->space;
    int count = s->type == DGRAM && s->head ? s->head->size : s->used;
    if (a[1] == 0x541b)
        return s->listening ? -EINVAL : copy_to_user(mm, a[2], &count, 4);
    if (a[1] != 0x5421)
        return -ENOTTY;
    if (copy_from_user(mm, &count, a[2], 4))
        return -EFAULT;
    f->flags = (f->flags & ~NONBLOCK) | (count ? NONBLOCK : 0);
    return 0;
}

int unix_option(struct task *t, struct local *s, uint64_t *a)
{
    struct space *mm = &t->proc->mm->space;
    bool set = a[8] == SYS_setsockopt;
    int value[3] = {0}, len = a[4], size = 4;
    if (s->netlink && set && (int)a[1] == 270)
        return netlink_option(t, s, a);
    if ((int)a[1] != 1)
        return -ENOPROTOOPT;
    if (!set && copy_from_user(mm, &len, a[4], 4))
        return -EFAULT;
    if (len < 0)
        return -EINVAL;
    int opt = a[2];
    if (set) {
        size = opt == 13 ? 8 : 4;
        if (len < size)
            return -EINVAL;
        if (copy_from_user(mm, value, a[3], size))
            return -EFAULT;
        switch (opt) {
        case 2:
            s->reuse = !!value[0];
            break;
        case 7:
        case 8: {
            unsigned n = value[0];
            int doubled = n > UNIX_CAP ? 2 * UNIX_CAP : 2 * n;
            if (opt == 7)
                s->sndbuf = doubled < 4608 ? 4608 : doubled;
            else
                s->rcvbuf = doubled < 2304 ? 2304 : doubled;
            break;
        }
        case 33: // SO_RCVBUFFORCE, udevd wants room for a whole boot
            if (!net_capable(t, CAP_NET_ADMIN))
                return -EPERM;
            s->rcvbuf = value[0] < 1152 ? 2304 : value[0] > INT32_MAX / 2 ? INT32_MAX : value[0] * 2;
            break;
        case 13:
            memcpy(s->linger, value, 8);
            break;
        case 16:
            s->passcred = !!value[0];
            break;
        default:
            return -ENOPROTOOPT;
        }
        return 0;
    }
    switch (opt) {
    case 2:
        value[0] = s->reuse;
        break;
    case 3:
        value[0] = s->type;
        break;
    case 4:
        value[0] = s->error;
        s->error = 0;
        break;
    case 7:
        value[0] = s->sndbuf;
        break;
    case 8:
        value[0] = s->rcvbuf;
        break;
    case 13:
        memcpy(value, s->linger, size = 8);
        break;
    case 16:
        value[0] = s->passcred;
        break;
    case 17:
    {
        struct cred c = cred_shown(t, s->peercred);
        memcpy(value, &c, size = 12);
    }
        break;
    case 30:
        value[0] = s->listening;
        break;
    default:
        return -ENOPROTOOPT;
    }
    if (len > size)
        len = size;
    if (len && copy_to_user(mm, a[3], value, len))
        return -EFAULT;
    return copy_to_user(mm, a[4], &len, 4);
}

void unix_proc(struct task *t)
{
    emit("Num       RefCount Protocol Flags    Type St Inode Path\n");
    for (struct local *s = locals; s; s = s->next) {
        if (s->inet || s->netlink || s->net != net_of(t))
            continue;
        emit("%08x: %08x 00000000 %08x %04x %02x %u", (uint64_t)s->ino, (uint64_t)s->file.refs,
             s->listening ? 65536UL : 0UL, (uint64_t)s->type, s->link || s->destination ? 3UL : 1UL,
             s->ino);
        if (s->name.len > 2) {
            char path[110] = {0};
            for (unsigned i = 0; i < s->name.len - 2; i++) {
                char c = s->name.addr.path[i];
                path[i] = !s->name.addr.path[0] && !c ? '@' : c;
            }
            emit(" %s", path);
        }
        emit("\n");
    }
}
