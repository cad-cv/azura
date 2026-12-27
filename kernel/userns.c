// User namespaces. The kernel keeps the IDs of the first one everywhere, the
// maps apply where system calls take or return them.
#include <kernel/ns.h>
#include <kernel/vfs.h>

#define NOBODY 65534
struct userns init_userns = {.ns = {.refs = 1, .kind = NS_USER, .ino = 0xeffffffd, .owner = &init_userns},
                             .uids = {1, {{0, 0, UINT32_MAX, 0}}}, .gids = {1, {{0, 0, UINT32_MAX, 0}}}};

static bool holds(struct task *t, enum capability cap)
{
    return t->priv.effective >> cap & 1;
}

bool own_capable(struct task *t, enum capability cap)
{
    return holds(t, cap);
}

// A namespace obeys its own capable tasks, those above it and its creator.
bool ns_capable(struct task *t, struct userns *ns, enum capability cap)
{
    for (; ns && t->user; ns = ns->parent) {
        if (ns == t->user)
            return holds(t, cap);
        if (ns->level <= t->user->level)
            return false;
        if (ns->parent == t->user && ns->uid == t->euid)
            return true;
    }
    return false;
}

static unsigned inward(const struct idmap *m, unsigned id)
{
    for (unsigned i = 0; i < m->count; i++)
        if (id - m->range[i].first < m->range[i].count)
            return m->range[i].kernel + (id - m->range[i].first);
    return UINT32_MAX;
}

static unsigned outward(const struct idmap *m, unsigned id)
{
    for (unsigned i = 0; i < m->count; i++)
        if (id - m->range[i].kernel < m->range[i].count)
            return m->range[i].first + (id - m->range[i].kernel);
    return UINT32_MAX;
}

static bool first(struct task *t)
{
    return !t->user || t->user == &init_userns;
}

unsigned uid_in(struct task *t, unsigned id)
{
    return first(t) ? id : inward(&t->user->uids, id);
}

unsigned gid_in(struct task *t, unsigned id)
{
    return first(t) ? id : inward(&t->user->gids, id);
}

bool uid_known(struct task *t, unsigned id)
{
    return first(t) || outward(&t->user->uids, id) != UINT32_MAX;
}

bool gid_known(struct task *t, unsigned id)
{
    return first(t) || outward(&t->user->gids, id) != UINT32_MAX;
}

unsigned uid_out(struct task *t, unsigned id)
{
    return first(t) ? id : uid_known(t, id) ? outward(&t->user->uids, id) : NOBODY;
}

unsigned gid_out(struct task *t, unsigned id)
{
    return first(t) ? id : gid_known(t, id) ? outward(&t->user->gids, id) : NOBODY;
}

bool inode_capable(struct task *t, struct inode *n, enum capability cap)
{
    return holds(t, cap) && (first(t) || (uid_known(t, n->uid) && gid_known(t, n->gid)));
}

struct userns *userns_new(struct task *t, long *err)
{
    // A process inside a chroot could otherwise get out with new privileges.
    *err = t->user->level >= 32 ? -ENOSPC : !uid_known(t, t->euid) || !gid_known(t, t->egid) ? -EPERM : -ENOMEM;
    struct userns *u = *err == -ENOMEM ? kmalloc(sizeof *u) : NULL;
    if (!u)
        return NULL;
    memset(u, 0, sizeof *u);
    ns_new(&u->ns, NS_USER, t->user); // the owner is the parent, which it keeps
    u->parent = t->user;
    u->level = t->user->level + 1;
    u->uid = t->euid;
    u->gid = t->egid;
    u->deny_groups = t->user->deny_groups;
    *err = 0;
    return u;
}

static bool field(const char **p, const char *end, unsigned *out)
{
    uint64_t n = 0;
    while (*p < end && (**p == ' ' || **p == '\t'))
        ++*p;
    const char *start = *p;
    while (*p < end && **p >= '0' && **p <= '9' && n <= UINT32_MAX)
        n = n * 10 + *(*p)++ - '0';
    *out = n;
    return *p > start && n <= UINT32_MAX;
}

static int parse(const char *p, const char *end, struct idmap *m)
{
    m->count = 0;
    while (p < end && *p) {
        if (m->count == ID_RANGES)
            return -EINVAL;
        struct idrange *r = &m->range[m->count++];
        if (!field(&p, end, &r->first) || !field(&p, end, &r->lower) || !field(&p, end, &r->count) || !r->count ||
            r->first + r->count < r->first || r->lower + r->count < r->lower)
            return -EINVAL;
        for (struct idrange *q = m->range; q < r; q++)
            if ((r->first < q->first + q->count && q->first < r->first + r->count) ||
                (r->lower < q->lower + q->count && q->lower < r->lower + r->count))
                return -EINVAL;
        while (p < end && (*p == ' ' || *p == '\t'))
            p++;
        if (p < end && *p && *p++ != '\n')
            return -EINVAL;
    }
    return m->count ? 0 : -EINVAL;
}

// Without privilege in the parent only the writer's own ID may be mapped, and
// a group only once setgroups is denied.
static bool may_map(struct task *t, struct userns *u, struct idmap *m, bool group)
{
    if (ns_capable(t, u->parent, group ? CAP_SETGID : CAP_SETUID))
        return true;
    return m->count == 1 && m->range[0].count == 1 && t->euid == u->uid &&
           m->range[0].kernel == (group ? t->egid : t->euid) && (!group || u->deny_groups);
}

long idmap_write(struct task *t, struct task *target, const char *name, uintptr_t from, size_t len, long pos)
{
    char text[1024];
    struct userns *u = target->user;
    if (!u || u == &init_userns || !ns_capable(t, u, CAP_SYS_ADMIN))
        return -EPERM;
    if (pos || !len || len >= sizeof text)
        return -EINVAL;
    if (copy_from_user(&t->proc->mm->space, text, from, len))
        return -EFAULT;
    text[len] = 0;
    if (same(name, "setgroups")) {
        if (len && text[len - 1] == '\n')
            text[len - 1] = 0;
        if (same(text, "deny")) {
            if (u->gids.count && !u->deny_groups)
                return -EPERM;
            u->deny_groups = true;
        } else if (!same(text, "allow"))
            return -EINVAL;
        else if (u->deny_groups)
            return -EPERM;
        return len;
    }
    bool group = same(name, "gid_map");
    static struct idmap m;
    struct idmap *to = group ? &u->gids : &u->uids;
    if (t->user != u && t->user != u->parent)
        return -EPERM;
    if (to->count) // once and for all
        return -EPERM;
    int err = parse(text, text + len, &m);
    if (err)
        return err;
    for (unsigned i = 0; i < m.count; i++) {
        struct idrange *r = &m.range[i];
        const struct idmap *up = group ? &u->parent->gids : &u->parent->uids;
        r->kernel = inward(up, r->lower);
        if (r->kernel == UINT32_MAX || inward(up, r->lower + r->count - 1) != r->kernel + r->count - 1)
            return -EPERM;
    }
    if (!may_map(t, u, &m, group))
        return -EPERM;
    *to = m;
    return len;
}

void idmap_show(struct task *reader, struct task *target, const char *name)
{
    struct userns *u = target->user ? target->user : &init_userns;
    if (same(name, "setgroups")) {
        emit("%s\n", u->deny_groups ? "deny" : "allow");
        return;
    }
    bool group = same(name, "gid_map");
    struct idmap *m = group ? &u->gids : &u->uids;
    for (unsigned i = 0; i < m->count; i++) {
        struct idrange *r = &m->range[i];
        // A reader inside sees the IDs of the parent, others see their own.
        bool inside = reader->user == u && u->parent;
        unsigned lower = inside ? r->lower : group ? gid_out(reader, r->kernel) : uid_out(reader, r->kernel);
        emit("%u %u %u\n", r->first, lower, r->count);
    }
}
