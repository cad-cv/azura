// Copies of mount trees for bind mounts, propagation and new namespaces.
#include <kernel/mount.h>

static bool copied(struct mount *m, struct mount *top, struct dentry *root, bool deep)
{
    if (m == top)
        return true;
    if (!deep || m->unbindable || !mount_below(m, top))
        return false;
    // Only what lies below the chosen directory. Whatever hangs on a mount
    // that stays behind stays behind too.
    for (struct mount *p = m; p != top; p = p->parent)
        if ((p != m && p->unbindable) || (p->parent == top && !dentry_below(p->covered, root)))
            return false;
    return true;
}

// The copy is not attached. ns is what its lower mounts will belong to.
struct mount *mount_copy(struct mount *top, struct dentry *root, bool deep, struct mntns *ns)
{
    bool ok = true;
    each_mount(m)
        m->twin = NULL;
    for (struct mount *m = mounts; m && ok; m = m->next) {
        if (m->twin || !copied(m, top, root, deep))
            continue;
        struct mount *c = mount_new(m->sb, m == top ? root : m->root, m->flags);
        if (!(ok = c))
            break;
        c->group = m->group;
        c->master = m->master;
        c->locked = m->locked;
        c->pinned = m->pinned;
        m->twin = c;
        c->twin = c; // a copy is no source
    }
    for (struct mount *m = mounts; m; m = m->next)
        if (m->twin && m->twin != m && m != top && ok)
            mount_attach(m->twin, m->parent->twin, m->covered, ns);
    struct mount *copy = top->twin;
    if (ok)
        return copy;
    for (struct mount *m = mounts, *next; m; m = next) {
        next = m->next;
        if (m->twin == m)
            mnt_put(m);
    }
    return NULL;
}

void mount_detach(struct mount *top)
{
    // A child holds its parent, so take the deepest first.
    for (;;) {
        struct mount *leaf = NULL;
        each_mount(m)
            if (m->parent && m != top && mount_below(m, top))
                leaf = m;
        if (!leaf)
            break;
        for (bool deeper = true; deeper;) {
            deeper = false;
            each_mount(m)
                if (m->parent == leaf) {
                    leaf = m;
                    deeper = true;
                    break;
                }
        }
        mount_unlink(leaf);
        mnt_put(leaf);
    }
    mount_unlink(top);
    mnt_put(top);
}

// A namespace of a less privileged user may neither uncover nor reopen what
// it inherits, and nothing it does spreads back.
struct mntns *mntns_copy(struct mntns *old, struct userns *owner)
{
    struct mntns *ns = kmalloc(sizeof *ns);
    if (!ns)
        return NULL;
    ns_new(&ns->ns, NS_MNT, owner);
    ns->root = mount_copy(old->root, old->root->root, true, ns);
    if (!ns->root) {
        ns_put(&ns->ns);
        return NULL;
    }
    ns->root->ns = ns;
    if (owner != old->ns.owner)
        each_mount(m)
            if (m->ns == ns) {
                m->locked = m->flags & (M_RO | M_NOSUID | M_NODEV | M_NOEXEC);
                m->pinned = m != ns->root;
                if (m->group)
                    m->master = m->group;
                m->group = 0;
            }
    return ns;
}
