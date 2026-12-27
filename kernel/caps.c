// Capability system calls and the prctl options that belong to credentials.
// task_access is the ptrace-read check that guards another user's /proc files.
#include <kernel/vfs.h>
#include <kernel/ns.h>

struct header { unsigned version; int pid; };
#define V1 0x19980330
#define V2 0x20071026
#define V3 0x20080522

// Returns 1 if the caller only asked for the version, or an error.
static int read_header(struct task *t, uintptr_t at, uintptr_t data, struct header *h)
{
    struct space *s = &t->proc->mm->space;
    if (copy_from_user(s, &h->version, at, 4))
        return -EFAULT;
    if (h->version != V1 && h->version != V2 && h->version != V3) {
        h->version = V3;
        return copy_to_user(s, at, &h->version, 4) ? -EFAULT : data ? -EINVAL : 1;
    }
    return copy_from_user(s, h, at, sizeof *h) ? -EFAULT : 0;
}

long capget(struct task *t, uintptr_t header, uintptr_t data)
{
    struct header h;
    int err = read_header(t, header, data, &h);
    if (err)
        return err > 0 ? 0 : err;
    if (!data)
        return 0;
    if (h.pid < 0)
        return -EINVAL;
    struct task *target = h.pid ? find_task(t, h.pid) : t;
    if (!target)
        return -ESRCH;
    const struct privileges *p = &target->priv;
    const unsigned words[6] = {p->effective, p->permitted, p->inheritable, p->effective >> 32,
                               p->permitted >> 32, p->inheritable >> 32};
    return copy_to_user(&t->proc->mm->space, data, words, h.version == V1 ? 12 : 24);
}

long capset(struct task *t, uintptr_t header, uintptr_t data)
{
    struct header h;
    int err = read_header(t, header, data, &h);
    if (err)
        return err > 0 ? -EINVAL : err;
    if (h.pid && (unsigned)h.pid != pid_out(t, t->tid))
        return -EPERM;
    unsigned w[6] = {0};
    if (copy_from_user(&t->proc->mm->space, w, data, h.version == V1 ? 12 : 24))
        return -EFAULT;
    uint64_t effective = (w[0] | (uint64_t)w[3] << 32) & CAP_ALL;
    uint64_t permitted = (w[1] | (uint64_t)w[4] << 32) & CAP_ALL;
    uint64_t inheritable = (w[2] | (uint64_t)w[5] << 32) & CAP_ALL;
    struct privileges *p = &t->priv;
    if ((!own_capable(t, CAP_SETPCAP) && inheritable & ~(p->inheritable | p->permitted)) ||
        inheritable & ~(p->inheritable | p->bounding) || permitted & ~p->permitted ||
        effective & ~permitted)
        return -EPERM;
    p->effective = effective;
    p->permitted = permitted;
    p->inheritable = inheritable;
    p->ambient &= permitted & inheritable;
    return 0;
}

static long secure_bits(struct task *t, uint64_t bits)
{
    unsigned old = t->priv.securebits, locks = old & 0xaa;
    if (bits & ~0xffUL || (old ^ bits) & (locks | locks >> 1) || !own_capable(t, CAP_SETPCAP))
        return -EPERM;
    t->priv.securebits = bits;
    return 0;
}

static long ambient(struct task *t, uint64_t *a)
{
    struct privileges *p = &t->priv;
    if (a[1] == 4) { // CLEAR_ALL
        if (a[2] || a[3] || a[4])
            return -EINVAL;
        p->ambient = 0;
        return 0;
    }
    if (a[2] > CAP_LAST || a[3] || a[4] || !a[1] || a[1] > 3)
        return -EINVAL;
    uint64_t bit = 1UL << a[2];
    if (a[1] == 1)
        return !!(p->ambient & bit);
    if (a[1] == 3)
        p->ambient &= ~bit;
    else if (!(p->permitted & p->inheritable & bit) || p->securebits & 64)
        return -EPERM;
    else
        p->ambient |= bit;
    return 0;
}

bool cred_prctl(struct task *t, uint64_t *a)
{
    struct privileges *p = &t->priv;
    switch ((int)a[0]) {
    case 3: a[0] = !t->proc->undumpable; break;
    case 4: // PR_SET_DUMPABLE. Only the kernel may choose 2.
        if (a[1] > 1) {
            a[0] = -EINVAL;
            break;
        }
        t->proc->undumpable = !a[1];
        a[0] = 0;
        break;
    case 1: // PR_SET_PDEATHSIG
        if (a[1] > 64)
            a[0] = -EINVAL;
        else {
            t->proc->death_signal = a[1];
            a[0] = 0;
        }
        break;
    case 2: a[0] = copy_to_user(&t->proc->mm->space, a[1], &t->proc->death_signal, 4); break;
    case 36:
        t->proc->subreaper = a[1];
        a[0] = 0;
        break;
    case 37: {
        int on = t->proc->subreaper;
        a[0] = copy_to_user(&t->proc->mm->space, a[1], &on, sizeof on);
        break;
    }
    case 7: a[0] = !!(p->securebits & 16); break;
    case 8: // PR_SET_KEEPCAPS
        if (a[1] > 1)
            a[0] = -EINVAL;
        else if (p->securebits & 32)
            a[0] = -EPERM;
        else {
            p->securebits = (p->securebits & ~16u) | (a[1] ? 16 : 0);
            a[0] = 0;
        }
        break;
    case 23: a[0] = a[1] > CAP_LAST ? -EINVAL : (long)(p->bounding >> a[1] & 1); break;
    case 24:
        if (!own_capable(t, CAP_SETPCAP))
            a[0] = -EPERM;
        else if (a[1] > CAP_LAST)
            a[0] = -EINVAL;
        else {
            p->bounding &= ~(1UL << a[1]);
            a[0] = 0;
        }
        break;
    case 27: a[0] = p->securebits; break;
    case 28: a[0] = secure_bits(t, a[1]); break;
    case 38: // PR_SET_NO_NEW_PRIVS, for good
        if (a[1] != 1 || a[2] || a[3] || a[4]) {
            a[0] = -EINVAL;
            break;
        }
        p->no_new_privs = true;
        a[0] = 0;
        break;
    case 39: a[0] = a[1] || a[2] || a[3] || a[4] ? -EINVAL : p->no_new_privs; break;
    case 47: a[0] = ambient(t, a); break;
    default: return false;
    }
    return true;
}

bool task_access(struct task *t, struct task *target)
{
    struct userns *user = target->user ? target->user : &init_userns;
    if (t->proc == target->proc || ns_capable(t, user, CAP_SYS_PTRACE))
        return true;
    return user == t->user && t->fsuid == target->uid && t->fsuid == target->euid && t->fsuid == target->suid &&
           t->fsgid == target->gid && t->fsgid == target->egid && t->fsgid == target->sgid &&
           !target->proc->undumpable && !(target->priv.permitted & ~t->priv.effective);
}
