// Namespace lifetime, unshare, setns, clone flags and the /proc/PID/ns files.
#include <kernel/clone.h>
#include <kernel/cgroup.h>
#include <kernel/ipc.h>
#include <kernel/mount.h>

static const uint64_t bits[NS_KINDS] = {CLONE_NEWNS,  CLONE_NEWUTS,    CLONE_NEWIPC, CLONE_NEWPID,
                                        CLONE_NEWNET, CLONE_NEWCGROUP, CLONE_NEWUSER};
const char *const ns_names[] = {"mnt", "uts", "ipc", "pid", "net", "cgroup", "user", "pid_for_children", NULL};

struct utsns init_utsns = {{1, NS_UTS, 0xeffffffe, &init_userns, NULL}, "virt", "localdomain"};
static struct cgroupns init_cgroupns = {{1, NS_CGROUP, 0xeffffffb, &init_userns, NULL}, &root_cgroup};
struct nsset init_nsset = {1,
                           {&init_mntns.ns, &init_utsns.ns, (struct ns *)&init_ipcns, &init_pidns.ns,
                            (struct ns *)&init_netns, &init_cgroupns.ns}};
static struct superblock nsfs = {.kind = NSFS, .dev = 4, .source = "nsfs", .mounts = 1};
static struct mount shown = {.sb = &nsfs, .refs = 1}; // the mount all these files belong to

void ns_new(struct ns *ns, enum ns_kind kind, struct userns *owner)
{
    static unsigned serial = 0xf0000001;
    *ns = (struct ns){.refs = 1, .kind = kind, .ino = serial++, .owner = owner};
    ns_get(&owner->ns);
}

void ns_free(struct ns *ns)
{
    do {
        struct ns *owner = &ns->owner->ns, *parent = NULL;
        switch (ns->kind) {
        case NS_MNT:
            if (((struct mntns *)ns)->root)
                mount_detach(((struct mntns *)ns)->root);
            break;
        case NS_IPC: ipcns_free(ns); break;
        case NS_NET: netns_free(ns); break;
        case NS_PID:
            parent = &((struct pidns *)ns)->parent->ns;
            pidns_free((struct pidns *)ns);
            break;
        case NS_CGROUP: ((struct cgroupns *)ns)->root->refs--; break;
        default: break;
        }
        kfree(ns);
        ns_put(parent);
        ns = owner;
    } while (ns && !ns_static(ns) && !--ns->refs);
}

static struct nsset *set_copy(struct nsset *old)
{
    struct nsset *s = kmalloc(sizeof *s);
    if (s) {
        *s = *old;
        s->refs = 1;
        for (unsigned i = 0; i < NS_USER; i++)
            ns_get(s->of[i]);
    }
    return s;
}

static void set_put(struct nsset *s)
{
    if (!s || s == &init_nsset || --s->refs)
        return;
    for (unsigned i = 0; i < NS_USER; i++)
        ns_put(s->of[i]);
    kfree(s);
}

void ns_start(struct task *t, struct task *parent)
{
    t->user = parent ? parent->user : &init_userns;
    t->ns = parent ? parent->ns : &init_nsset;
    ns_get(&t->user->ns);
    if (t->ns != &init_nsset)
        t->ns->refs++;
}

void ns_exit(struct task *t)
{
    if (!t->ns)
        return;
    struct nsset *s = t->ns;
    struct userns *u = t->user;
    t->ns = NULL;
    t->user = NULL;
    set_put(s);
    ns_put(&u->ns);
}

struct utsns *uts_of(struct task *t)
{
    return (struct utsns *)(t->ns ? t->ns->of[NS_UTS] : &init_utsns.ns);
}

static struct ns *make(struct task *t, enum ns_kind kind, struct userns *owner)
{
    struct ns *old = t->ns->of[kind];
    switch (kind) {
    case NS_MNT: return (struct ns *)mntns_copy((struct mntns *)old, owner);
    case NS_IPC: return ipcns_new(owner);
    case NS_PID: return (struct ns *)pidns_new(pidns_of(t), owner);
    case NS_NET: return netns_new(owner);
    case NS_CGROUP: return (struct ns *)cgroupns_new(t, owner);
    default: {
        struct utsns *u = kmalloc(sizeof *u);
        if (u) {
            *u = *(struct utsns *)old;
            ns_new(&u->ns, NS_UTS, owner);
        }
        return u ? &u->ns : NULL;
    }
    }
}

// The new sets for flags. Nothing of t changes.
long ns_prepare(struct task *t, uint64_t flags, struct userns **user, struct nsset **set)
{
    long err = 0;
    *user = t->user;
    *set = t->ns;
    if (flags & CLONE_NEWUSER) {
        if (!(*user = userns_new(t, &err)))
            return err;
    } else {
        ns_get(&t->user->ns);
        if ((flags & NS_FLAGS) && !own_capable(t, CAP_SYS_ADMIN))
            err = -EPERM;
    }
    if (!err && (flags & NS_FLAGS & ~CLONE_NEWUSER)) {
        struct nsset *s = set_copy(t->ns);
        err = s ? 0 : -ENOMEM;
        *set = s;
        for (unsigned i = 0; !err && i < NS_USER; i++) {
            if (!(flags & bits[i]))
                continue;
            struct ns *fresh = make(t, i, *user);
            if (!fresh) {
                err = i == NS_PID && pidns_of(t)->level + 1 == PID_LEVELS ? -ENOSPC : -ENOMEM;
                break;
            }
            ns_put(s->of[i]);
            s->of[i] = fresh;
        }
        if (err)
            set_put(s);
    } else if (!err)
        t->ns->refs++;
    if (err)
        ns_put(&(*user)->ns);
    return err;
}

// After mntns_copy the twins tell where the old positions went.
static void enter_copy(struct fs *fs)
{
    struct mount **at[] = {&fs->rootmnt, &fs->cwdmnt};
    for (unsigned i = 0; i < 2; i++) {
        struct mount *old = *at[i];
        if (old && old->twin && old->twin != old) {
            *at[i] = mnt_get(old->twin);
            mnt_put(old);
        }
    }
}

// All capabilities, but only over what the new namespace owns.
static void empower(struct task *t)
{
    t->priv.permitted = t->priv.effective = t->priv.bounding = CAP_ALL;
    t->priv.inheritable = t->priv.ambient = 0;
    t->priv.securebits = 0;
}

void ns_cancel(struct userns *user, struct nsset *set)
{
    set_put(set);
    ns_put(&user->ns);
}

void ns_commit(struct task *t, uint64_t flags, struct userns *user, struct nsset *set)
{
    if (flags & CLONE_NEWNS)
        enter_copy(t->proc->fs);
    struct userns *u = t->user;
    struct nsset *s = t->ns;
    t->user = user;
    t->ns = set;
    if (flags & CLONE_NEWUSER)
        empower(t);
    set_put(s);
    ns_put(&u->ns);
}

long unshare_call(struct task *t, uint64_t *a)
{
    uint64_t flags = (unsigned)a[0], known = NS_FLAGS | 0x40f00; // FS, FILES, VM, SIGHAND, THREAD, SYSVSEM
    bool threads = t->proc->refs > 1;
    struct userns *user;
    struct nsset *set;
    struct fs *own = NULL;
    if (flags & ~known)
        return -EINVAL;
    // Threads share one filesystem view and one user namespace.
    if (threads && (flags & (CLONE_NEWNS | CLONE_NEWUSER | CLONE_THREAD | CLONE_VM | CLONE_FILES | CLONE_SIGHAND)))
        return -EINVAL;
    if (threads && (flags & 0x600))
        return -ENOMEM;
    if ((flags & CLONE_NEWPID) && t->ns->of[NS_PID] != &pidns_of(t)->ns)
        return -EINVAL;
    // Other mounts or capabilities are not for those who share the view.
    if ((flags & (CLONE_FS | CLONE_NEWNS | CLONE_NEWUSER)) && fs_shared(t->proc->fs) && !(own = fs_copy(t->proc->fs)))
        return -ENOMEM;
    long err = flags & NS_FLAGS ? ns_prepare(t, flags, &user, &set) : 0;
    if (err) {
        fs_put(own);
        return err;
    }
    if (own) {
        fs_put(t->proc->fs);
        t->proc->fs = own;
    }
    if (flags & NS_FLAGS)
        ns_commit(t, flags, user, set);
    return 0;
}

static struct ns *current_ns(struct task *t, unsigned kind)
{
    if (!t->ns)
        return NULL;
    return kind == NS_USER  ? &t->user->ns
           : kind == NS_PID ? &pidns_of(t)->ns
           : kind > NS_USER ? t->ns->of[NS_PID]
                            : t->ns->of[kind];
}

static bool ancestor(struct userns *u, struct userns *of)
{
    while (of && of != u)
        of = of->parent;
    return of;
}

// Whether t may enter ns. user is the user namespace it will have then.
static long permit(struct task *t, struct ns *ns, struct userns *user)
{
    if (ns->kind == NS_USER) {
        struct userns *u = (struct userns *)ns;
        return u == t->user || t->proc->refs > 1 || fs_shared(t->proc->fs) ? -EINVAL
               : ns_capable(t, u, CAP_SYS_ADMIN)                           ? 0
                                                                           : -EPERM;
    }
    bool gained = user != t->user && ancestor(user, ns->owner); // entering that one gives all capabilities
    if (!gained && (!ns_capable(t, ns->owner, CAP_SYS_ADMIN) || !own_capable(t, CAP_SYS_ADMIN)))
        return -EPERM;
    if (ns->kind == NS_MNT && (t->proc->refs > 1 || fs_shared(t->proc->fs)))
        return -EINVAL;
    if (ns->kind == NS_PID) { // only the own one or one below
        struct pidns *p = (struct pidns *)ns;
        while (p && p != pidns_of(t))
            p = p->parent;
        return p ? 0 : -EINVAL;
    }
    return 0;
}

static void enter(struct task *t, struct ns *ns)
{
    if (ns->kind == NS_USER) {
        struct userns *old = t->user;
        t->user = (struct userns *)ns_get(ns);
        empower(t);
        ns_put(&old->ns);
        return;
    }
    ns_put(t->ns->of[ns->kind]);
    t->ns->of[ns->kind] = ns_get(ns);
    if (ns->kind != NS_MNT)
        return;
    struct mount *m = ((struct mntns *)ns)->root;
    struct dentry *d = m->root;
    mount_follow(&m, &d);
    struct fs *fs = t->proc->fs;
    struct dentry *olds[] = {fs->root, fs->cwd};
    struct mount *mnts[] = {fs->rootmnt, fs->cwdmnt};
    fs->root = fs->cwd = d;
    fs->rootmnt = fs->cwdmnt = m;
    for (unsigned i = 0; i < 2; i++) {
        retain(d);
        mnt_get(m);
        release(olds[i]);
        mnt_put(mnts[i]);
    }
}

long setns_call(struct task *t, uint64_t *a)
{
    struct file *f = getfile(t, a[0]);
    uint64_t flags = (unsigned)a[1];
    struct ns *list[NS_KINDS] = {0};
    if (!f)
        return -EBADF;
    if (f->pidfd) {
        struct task *w = pidfd_task(f);
        if (!flags || (flags & ~NS_FLAGS))
            return -EINVAL;
        if (!w || !w->ns)
            return -ESRCH;
        if (!task_access(t, w))
            return -EPERM;
        for (unsigned i = 0; i < NS_KINDS; i++)
            if (flags & bits[i])
                list[i] = current_ns(w, i);
    } else {
        struct ns *ns = f->entry && f->entry->node->sb == &nsfs ? (struct ns *)f->entry->node->arg : NULL;
        if (!ns || (flags && flags != bits[ns->kind]))
            return -EINVAL;
        list[ns->kind] = ns;
    }
    struct userns *user = list[NS_USER] ? (struct userns *)list[NS_USER] : t->user;
    for (unsigned i = 0; i < NS_KINDS; i++) {
        long err = list[i] ? permit(t, list[i], user) : 0;
        if (err)
            return err;
    }
    struct nsset *s = set_copy(t->ns);
    if (!s)
        return -ENOMEM;
    set_put(t->ns);
    t->ns = s;
    for (unsigned i = NS_KINDS; i--;) // the user namespace first
        if (list[i])
            enter(t, list[i]);
    return 0;
}

struct dentry *ns_dentry(struct ns *ns)
{
    if (ns->file) {
        retain(ns->file);
        return ns->file;
    }
    struct dentry *d = create(NULL, ns_names[ns->kind], REG | 0444, NULL);
    if (!d)
        return NULL;
    memcpy(d->name, ns_names[ns->kind], length(ns_names[ns->kind]) + 1);
    d->node->sb = &nsfs;
    d->node->ino = ns->ino;
    d->node->arg = (uintptr_t)ns_get(ns);
    ns->file = d;
    return d;
}

// The caller releases the result.
struct dentry *ns_file(struct task *target, const char *name)
{
    for (unsigned i = 0; ns_names[i]; i++)
        if (same(ns_names[i], name)) {
            struct ns *ns = current_ns(target, i);
            return ns ? ns_dentry(ns) : NULL;
        }
    return NULL;
}

struct mount *ns_mount(void)
{
    return &shown;
}

int ns_name(struct dentry *d, char *out)
{
    unsigned n = length(d->name), ino = d->node->ino, i = 0;
    char digits[10];
    memcpy(out, d->name, n);
    out[n++] = ':';
    out[n++] = '[';
    do
        digits[i++] = '0' + ino % 10;
    while (ino /= 10);
    while (i)
        out[n++] = digits[--i];
    out[n++] = ']';
    out[n] = 0;
    return n;
}

int ns_ioctl(struct task *t, struct dentry *d, unsigned cmd, uintptr_t out)
{
    struct ns *ns = (struct ns *)d->node->arg, *next = NULL;
    switch (cmd) {
    case 0xb701:
        next = ns->kind == NS_USER ? &((struct userns *)ns)->parent->ns : &ns->owner->ns;
        break; // NS_GET_USERNS
    case 0xb702: // NS_GET_PARENT
        if (ns->kind != NS_USER && ns->kind != NS_PID)
            return -EINVAL;
        next = ns->kind == NS_USER ? &((struct userns *)ns)->parent->ns : &((struct pidns *)ns)->parent->ns;
        break;
    case 0xb703: return bits[ns->kind];
    case 0xb704: // NS_GET_OWNER_UID
        if (ns->kind != NS_USER)
            return -EINVAL;
        else {
            unsigned uid = uid_out(t, ((struct userns *)ns)->uid);
            return copy_to_user(&t->proc->mm->space, out, &uid, sizeof uid);
        }
    default: return -ENOTTY;
    }
    if (!next || !ns_capable(t, next->kind == NS_USER ? (struct userns *)next : next->owner, CAP_SYS_ADMIN))
        return -EPERM;
    struct dentry *e = ns_dentry(next);
    if (!e)
        return -ENOMEM;
    int fd = install_at(t, ns_mount(), e, CLOEXEC);
    release(e);
    return fd;
}
