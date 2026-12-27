// NETLINK_KOBJECT_UEVENT sockets. The kernel tells group 1 about devices, udevd
// passes its own findings on to group 2 and to single ports.
#include <kernel/unix.h>
#include <kernel/poll.h>
#include <kernel/sysdev.h>

struct nladdr {
    uint16_t family, pad;
    uint32_t pid, groups;
};
#define KERNEL_GROUP 1

static struct message *copy(const char *data, size_t n, struct nladdr from, struct cred sender)
{
    struct message *m = kmalloc(sizeof *m + n);
    if (!m)
        return NULL;
    *m = (struct message){.refs = 1, .size = n, .sender = sender, .name.len = sizeof from};
    memcpy(&m->name.addr, &from, sizeof from);
    memcpy(m->data, data, n);
    return m;
}

// A listener that does not keep up learns that it missed something.
static bool deliver(struct local *s, const char *data, size_t n, struct nladdr from, struct cred sender)
{
    struct message *m = s->used + n > (unsigned)s->rcvbuf ? NULL : copy(data, n, from, sender);
    if (!m) {
        s->error = 105;
        unix_edge(s, POLL_IN);
        return false;
    }
    if (s->tail)
        s->tail->next = m;
    else
        s->head = m;
    s->tail = m;
    s->used += n;
    s->packets++;
    unix_edge(s, POLL_IN);
    return true;
}

// Only the first network hears about devices, containers have none.
void uevent_broadcast(const char *data, size_t n)
{
    for (struct local *s = locals; s; s = s->next)
        if (s->uevent && !s->net->slot && s->groups & KERNEL_GROUP)
            deliver(s, data, n, (struct nladdr){16, 0, 0, KERNEL_GROUP}, (struct cred){0, 0, 0});
}

long uevent_send(struct task *t, struct local *s, struct msg *h, const char *data, size_t n)
{
    struct nladdr to = {.family = 16};
    if (h->namelen) {
        if (h->namelen < sizeof to)
            return -EINVAL;
        if (copy_from_user(&t->proc->mm->space, &to, h->name, sizeof to))
            return -EFAULT;
        if (to.family != 16)
            return -EINVAL;
    }
    if ((to.pid || to.groups) && !net_capable(t, CAP_NET_ADMIN))
        return -EPERM;
    struct nladdr from = {16, 0, s->port, 0};
    struct cred sender = {t->proc->pid, t->uid, t->gid};
    if (to.groups) {
        from.groups = to.groups & -to.groups; // Linux uses the lowest one
        for (struct local *p = locals; p; p = p->next)
            if (p != s && p->uevent && p->net == s->net && p->groups & from.groups)
                deliver(p, data, n, from, sender);
    }
    from.groups = 0;
    if (!to.pid)
        return n; // the kernel ignores what it is told
    for (struct local *p = locals; p; p = p->next)
        if (p->uevent && p->net == s->net && p->port == to.pid)
            return deliver(p, data, n, from, sender) ? (long)n : -EAGAIN;
    return -ECONNREFUSED;
}
