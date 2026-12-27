// Ancillary data for local sockets. Import references only at enqueue,
// and publish received descriptors only after successful user copies.
#include <kernel/unix.h>

struct control {
    size_t len;
    int level, type;
};
#define ALIGN8(n) (((n) + 7UL) & ~7UL)

int import_rights(struct task *t, struct msg *h, struct message *m)
{
    struct file *files[MAX_RIGHTS];
    unsigned count = 0;
    if (h->space > 65536)
        return -ENOBUFS;
    for (size_t off = 0; off + sizeof(struct control) <= h->space;) {
        struct control c;
        uintptr_t addr = h->control + off;
        if (stable_from_user(t, &c, addr, sizeof c))
            return -EFAULT;
        if (c.len < sizeof c || c.len > h->space - off)
            return -EINVAL;
        size_t len = c.len - sizeof c;
        addr += sizeof c;
        off += ALIGN8(c.len);
        if (c.level != 1)
            continue;
        if (c.type == 2) {
            struct cred u;
            if (len != sizeof u)
                return -EINVAL;
            if (stable_from_user(t, &u, addr, len))
                return -EFAULT;
            // Messages carry global numbers.
            u.pid = pid_in(t, u.pid);
            u.uid = uid_in(t, u.uid);
            u.gid = gid_in(t, u.gid);
            if (u.uid == -1 || u.gid == -1)
                return -EINVAL;
            if ((unsigned)u.pid != t->proc->pid && !ns_capable(t, pidns_of(t)->ns.owner, CAP_SYS_ADMIN))
                return -EPERM;
            if ((unsigned)u.uid != t->uid && (unsigned)u.uid != t->euid && (unsigned)u.uid != t->suid &&
                !own_capable(t, CAP_SETUID))
                return -EPERM;
            if ((unsigned)u.gid != t->gid && (unsigned)u.gid != t->egid && (unsigned)u.gid != t->sgid &&
                !own_capable(t, CAP_SETGID))
                return -EPERM;
            if ((unsigned)u.pid != t->proc->pid && !proc_task(u.pid))
                return -ESRCH;
            m->sender = u;
        } else if (c.type == 1) {
            if (len / 4 > MAX_RIGHTS - count)
                return -EINVAL;
            for (unsigned i = 0; i < len / 4; i++) {
                int fd;
                if (stable_from_user(t, &fd, addr + i * 4, 4))
                    return -EFAULT;
                if (!(files[count++] = getfile(t, fd)))
                    return -EBADF;
                if (files[count - 1]->uring) // a cycle nobody could collect
                    return -EINVAL;
            }
        } else
            return -EINVAL;
    }
    if (!count)
        return 0;
    struct rights *r = kmalloc(sizeof *r + count * sizeof *files);
    if (!r)
        return -ENOMEM;
    r->count = count;
    for (unsigned i = 0; i < count; i++) {
        struct file *f = r->files[i] = files[i];
        f->refs++;
        if (f->socket)
            f->socket->flying++;
    }
    m->rights = r;
    return 0;
}

void drop_rights(struct rights *r)
{
    if (!r)
        return;
    for (unsigned i = 0; i < r->count; i++) {
        struct file *f = r->files[i];
        if (f->socket)
            f->socket->flying--;
        file_put(f);
    }
    kfree(r);
}

static int append(struct task *t, struct msg *h, size_t capacity, int level, int type,
                  const void *data, unsigned len)
{
    uintptr_t addr = h->control + h->space;
    size_t left = capacity - h->space;
    struct control c = {sizeof c + len, level, type};
    if (left < c.len) {
        h->flags |= CTRUNC;
        if (left < sizeof c)
            return 0;
        c.len = left;
    }
    struct space *mm = &t->proc->mm->space;
    if (copy_to_user(mm, addr, &c, sizeof c) ||
        copy_to_user(mm, addr + sizeof c, data, c.len - sizeof c))
        return -EFAULT;
    h->space += ALIGN8(c.len) < left ? ALIGN8(c.len) : left;
    return 0;
}

int export_control(struct task *t, struct msg *h, struct message *m, bool creds, unsigned *last)
{
    size_t capacity = h->space;
    h->space = 0;
    struct cred from = cred_shown(t, m->sender);
    if (creds && append(t, h, capacity, 1, 2, &from, sizeof from))
        return -EFAULT;
    if (m->ttl && append(t, h, capacity, 0, 2, &m->ttl, sizeof m->ttl))
        return -EFAULT;
    // The offender's address tells the families apart: 16 or 28 bytes behind 16.
    bool v6 = m->report > 32;
    if (m->report && append(t, h, capacity, v6 ? 41 : 0, v6 ? 25 : 11, m->data, m->report))
        return -EFAULT;
    struct rights *r = m->rights;
    if (!r)
        return 0;
    size_t left = capacity - h->space;
    unsigned count = 0;
    int slots[MAX_RIGHTS];
    for (unsigned i = 0; i < t->proc->fd_limit && count < r->count; i++) {
        if (left < sizeof(struct control) + (count + 1) * 4)
            break;
        if (!getfile(t, i))
            slots[count++] = i;
    }
    if (count)
        *last = slots[count - 1];
    if (count < r->count)
        h->flags |= CTRUNC;
    if (count && append(t, h, capacity, 1, 1, slots, count * 4))
        return -EFAULT;
    return count;
}
