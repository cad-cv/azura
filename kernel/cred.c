// User and group IDs of a thread, their system calls and setuid exec.
#include <kernel/sysno.h>
#include <kernel/ns.h>
#include <kernel/xattr.h>

#define NOBODY UINT32_MAX
#define NOROOT 1u
#define NO_FIXUP 4u
#define KEEP 16u
// Capabilities that follow the filesystem user ID.
#define FS_CAPS (1UL << CAP_CHOWN | 1UL << CAP_DAC_OVERRIDE | 1UL << CAP_DAC_READ_SEARCH | \
                 1UL << CAP_FOWNER | 1UL << CAP_FSETID | 1UL << CAP_LINUX_IMMUTABLE |      \
                 1UL << CAP_MKNOD | 1UL << CAP_MAC_OVERRIDE)

// Over the machine itself, so never inside another user namespace.
bool capable(struct task *t, enum capability cap)
{
    return t->user == &init_userns && (t->priv.effective >> cap & 1);
}

// What user ID 0 of the caller's namespace is, NOBODY if it has none.
static unsigned root_of(struct task *t)
{
    return uid_in(t, 0);
}

void cred_start(struct task *t, struct task *p)
{
    ns_start(t, p);
    if (!p) {
        t->uid = t->euid = t->suid = t->fsuid = 0;
        t->gid = t->egid = t->sgid = t->fsgid = t->ngroups = 0;
        t->priv = (struct privileges){CAP_ALL, CAP_ALL, 0, CAP_ALL, 0, 0, false, false};
        return;
    }
    t->uid = p->uid, t->euid = p->euid, t->suid = p->suid, t->fsuid = p->fsuid;
    t->gid = p->gid, t->egid = p->egid, t->sgid = p->sgid, t->fsgid = p->fsgid;
    t->ngroups = p->ngroups;
    memcpy(t->supplementary, p->supplementary, sizeof t->supplementary);
    t->priv = p->priv;
    t->priv.crowded = false;
}

static long groups(struct task *t, uint64_t *a)
{
    struct space *s = &t->proc->mm->space;
    int n = a[0];
    if (a[8] == SYS_getgroups) {
        if (n < 0 || (n && (unsigned)n < t->ngroups))
            return -EINVAL;
        unsigned shown[64];
        for (unsigned i = 0; i < t->ngroups; i++)
            shown[i] = gid_out(t, t->supplementary[i]);
        if (n && t->ngroups && copy_to_user(s, a[1], shown, t->ngroups * sizeof(unsigned)))
            return -EFAULT;
        return t->ngroups;
    }
    if (!own_capable(t, CAP_SETGID) || t->user->deny_groups || !t->user->gids.count)
        return -EPERM;
    unsigned list[64];
    if (n < 0 || n > 64)
        return -EINVAL;
    if (n && copy_from_user(s, list, a[1], n * sizeof(unsigned)))
        return -EFAULT;
    for (int i = 0; i < n; i++)
        if ((list[i] = gid_in(t, list[i])) == NOBODY)
            return -EINVAL;
    memcpy(t->supplementary, list, n * sizeof(unsigned));
    t->ngroups = n;
    return 0;
}

static void fs_caps(struct task *t, unsigned old)
{
    unsigned root = root_of(t);
    if (t->priv.securebits & NO_FIXUP)
        return;
    if (old == root && t->fsuid != root)
        t->priv.effective &= ~FS_CAPS;
    if (old != root && t->fsuid == root)
        t->priv.effective |= FS_CAPS & t->priv.permitted;
}

// Linux cap_emulate_setxuid: leaving root drops its privileges.
static void fixup(struct task *t, unsigned r, unsigned e, unsigned s)
{
    struct privileges *p = &t->priv;
    unsigned root = root_of(t);
    if (p->securebits & NO_FIXUP)
        return;
    if ((r == root || e == root || s == root) && t->uid != root && t->euid != root && t->suid != root) {
        if (!(p->securebits & KEEP))
            p->permitted = p->effective = 0;
        p->ambient = 0;
    }
    if (e == root && t->euid != root)
        p->effective = 0;
    if (e != root && t->euid == root)
        p->effective = p->permitted;
}

long credentials(struct task *t, uint64_t *a)
{
    unsigned nr = a[8], x = a[0], y = a[1], z = a[2];
    if (nr == SYS_getgroups || nr == SYS_setgroups)
        return groups(t, a);
    bool group =
        nr == SYS_setregid || nr == SYS_setgid || nr == SYS_setresgid || nr == SYS_getresgid || nr == SYS_setfsgid;
    unsigned *r = group ? &t->gid : &t->uid;
    unsigned *e = group ? &t->egid : &t->euid;
    unsigned *v = group ? &t->sgid : &t->suid;
    unsigned *fs = group ? &t->fsgid : &t->fsuid;
    if (nr == SYS_getresuid || nr == SYS_getresgid) {
        struct space *s = &t->proc->mm->space;
        unsigned ids[] = {*r, *e, *v};
        for (unsigned i = 0; i < 3; i++)
            ids[i] = group ? gid_out(t, ids[i]) : uid_out(t, ids[i]);
        return copy_to_user(s, a[0], ids, 4) || copy_to_user(s, a[1], ids + 1, 4) ||
            copy_to_user(s, a[2], ids + 2, 4) ? -EFAULT : 0;
    }
    if (t->user != &init_userns) { // an ID without a mapping is no ID
        unsigned *ids[] = {&x, &y, &z}, count = nr == SYS_setresuid || nr == SYS_setresgid ? 3
                                                : nr == SYS_setregid || nr == SYS_setreuid ? 2
                                                                                           : 1;
        for (unsigned i = 0; i < count; i++)
            if (*ids[i] != NOBODY && (*ids[i] = group ? gid_in(t, *ids[i]) : uid_in(t, *ids[i])) == NOBODY)
                return nr == SYS_setfsuid || nr == SYS_setfsgid ? (long)(group ? gid_out(t, *fs) : uid_out(t, *fs))
                                                                : -EINVAL;
    }
    bool power = own_capable(t, group ? CAP_SETGID : CAP_SETUID);
    const unsigned oldr = *r, olde = *e, oldv = *v, oldfs = *fs;
    if (nr == SYS_setfsuid || nr == SYS_setfsgid) {
        if (x != NOBODY && x != oldfs && (power || x == oldr || x == olde || x == oldv)) {
            *fs = x;
            t->proc->undumpable = true;
            if (!group)
                fs_caps(t, oldfs);
        }
        return group ? gid_out(t, oldfs) : uid_out(t, oldfs);
    }
    if (nr == SYS_setgid || nr == SYS_setuid) {
        if (x == NOBODY)
            return -EINVAL;
        if (!power && x != oldr && x != oldv)
            return -EPERM;
        if (power)
            *r = *v = x;
        *e = x;
    } else if (nr == SYS_setregid || nr == SYS_setreuid) {
        if (!power && ((x != NOBODY && x != oldr && x != olde) ||
                       (y != NOBODY && y != oldr && y != olde && y != oldv)))
            return -EPERM;
        if (x != NOBODY)
            *r = x;
        if (y != NOBODY)
            *e = y;
        if (x != NOBODY || (y != NOBODY && y != oldr))
            *v = *e;
    } else {
        const unsigned ids[] = {x, y, z};
        for (unsigned i = 0; i < 3; i++)
            if (!power && ids[i] != NOBODY && ids[i] != oldr && ids[i] != olde && ids[i] != oldv)
                return -EPERM;
        if (x != NOBODY)
            *r = x;
        if (y != NOBODY)
            *e = y;
        if (z != NOBODY)
            *v = z;
    }
    *fs = *e;
    if (*e != olde || *fs != oldfs)
        t->proc->undumpable = true;
    if (!group) {
        fixup(t, oldr, olde, oldv);
        if (*r != oldr)
            t->priv.crowded = limit_crowded(t);
    }
    return 0;
}

// access(2) judges by the real IDs, so a setuid program can ask on behalf
// of its caller. Capabilities count only if the real user is root.
struct access_creds cred_real(struct task *t)
{
    struct access_creds old = {t->fsuid, t->fsgid, t->priv.effective};
    t->fsuid = t->uid;
    t->fsgid = t->gid;
    if (!(t->priv.securebits & NO_FIXUP))
        t->priv.effective = t->uid != root_of(t) ? 0 : t->priv.permitted;
    return old;
}

void cred_restore(struct task *t, struct access_creds old)
{
    t->fsuid = old.fsuid;
    t->fsgid = old.fsgid;
    t->priv.effective = old.effective;
}

// Linux bprm_caps_from_vfs_caps. Adds what the file grants to c->permitted.
static int file_caps(struct task *t, struct inode *n, bool nosuid, struct exec_creds *c, bool *found, bool *effective)
{
    const struct extra *x = n->extra;
    unsigned w[6] = {0};
    if (!x || x->cap_size < 12 || nosuid)
        return 0;
    memcpy(w, x->cap, x->cap_size);
    unsigned version = w[0] >> 24;
    // Those of version 3 belong to the root of one user namespace.
    if (x->cap_size != (version == 1 ? 12 : version == 2 ? 20 : version == 3 ? 24 : 0) || (w[5] && w[5] != root_of(t)))
        return 0;
    if (version == 1)
        w[3] = w[4] = 0;
    uint64_t permitted = (w[1] | (uint64_t)w[3] << 32) & CAP_ALL;
    uint64_t inheritable = (w[2] | (uint64_t)w[4] << 32) & CAP_ALL;
    *found = true;
    *effective = w[0] & 1;
    c->permitted = (permitted & t->priv.bounding) | (inheritable & t->priv.inheritable);
    // A program that cannot check its capabilities must get all or not run.
    return *effective && permitted & ~c->permitted ? -EPERM : 0;
}

// The set-ID bits, file capabilities and root, as Linux combines them.
int cred_exec(struct task *t, struct inode *n, bool nosuid, struct exec_creds *c)
{
    const struct privileges *p = &t->priv;
    *c = (struct exec_creds){.uid = t->uid, .euid = t->euid, .gid = t->gid, .egid = t->egid};
    // A debugger without privilege must not gain some through its tracee.
    bool traced = t->trace.tracer && !ns_capable(t->trace.tracer, t->user, CAP_SYS_PTRACE);
    // Nor somebody who can change its directory and umask.
    bool shared = fs_shared(t->proc->fs);
    unsigned zero = root_of(t);
    if (!p->no_new_privs && !traced && !(shared && !own_capable(t, CAP_SETUID)) && !nosuid && uid_known(t, n->uid) &&
        gid_known(t, n->gid)) {
        if (n->mode & 04000)
            c->euid = n->uid;
        if ((n->mode & 02010) == 02010)
            c->egid = n->gid;
    }
    bool found = false, effective = false;
    int err = file_caps(t, n, nosuid, c, &found, &effective);
    if (err)
        return err;
    // A set-user-ID root program with capabilities gets only those.
    bool root = !(p->securebits & NOROOT) && (c->uid == zero || c->euid == zero) &&
                !(found && c->uid != zero && c->euid == zero);
    if (root) {
        c->permitted = p->bounding | p->inheritable;
        effective |= c->euid == zero;
    }
    // A thread that may not gain privileges keeps at most what it had.
    if (p->no_new_privs || shared || (traced && found))
        c->permitted &= p->permitted;
    bool set = c->euid != t->uid || c->egid != t->gid;
    c->ambient = set || found ? 0 : p->ambient;
    c->permitted |= c->ambient;
    c->effective = effective ? c->permitted : c->ambient;
    c->secure = set || (t->uid != zero && (effective || c->permitted & ~c->ambient));
    c->undumpable = set || (found && c->permitted & ~p->permitted) || !fs_access(t, n, 4);
    return 0;
}

void cred_commit(struct task *t, const struct exec_creds *c)
{
    t->euid = t->suid = t->fsuid = c->euid;
    t->egid = t->sgid = t->fsgid = c->egid;
    t->priv.permitted = c->permitted;
    t->priv.effective = c->effective;
    t->priv.ambient = c->ambient;
    t->priv.securebits &= ~KEEP;
    t->priv.crowded = false;
    t->proc->undumpable = c->undumpable;
}

bool may_signal(struct task *t, struct task *target, int sig)
{
    return target->proc == t->proc || t->euid == target->suid || t->euid == target->uid ||
           t->uid == target->suid || t->uid == target->uid ||
           ns_capable(t, target->user ? target->user : &init_userns, CAP_KILL) ||
           (sig == 18 && target->proc->sid == t->proc->sid);
}
