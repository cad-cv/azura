// Linux process groups, session membership and controlling console.
#include <kernel/sysno.h>
#include <kernel/signal.h>
#include <kernel/tty.h>
#include <kernel/ns.h>

static struct task *find(int id, bool group)
{
    TASK_EACH(i) {
        struct task *t = processes[i];
        if (t && t == t->proc->head && (group ? t->proc->pgid : t->proc->pid) == (unsigned)id)
            return t;
    }
    return NULL;
}

long session_call(struct task *t, int nr, int pid, int pgid)
{
    if (nr == SYS_setsid) {
        if (t->proc->leader || find(t->proc->pid, true))
            return -EPERM;
        t->proc->leader = true;
        t->proc->ctty = NULL;
        t->proc->sid = t->proc->pgid = t->proc->pid;
        return pid_out(t, t->proc->pid);
    }
    if (nr == SYS_setpgid && pgid < 0)
        return -EINVAL;
    if ((pid && !(pid = pid_in(t, pid))) || (nr == SYS_setpgid && pgid && !(pgid = pid_in(t, pgid))))
        return -ESRCH;
    struct task *p = pid ? find(pid, false) : t;
    if (!p)
        return -ESRCH;
    if (nr == SYS_getpgid)
        return pid_out(t, p->proc->pgid);
    if (nr == SYS_getsid)
        return pid_out(t, p->proc->sid);
    if (p->proc != t->proc) {
        if (p->proc->parent != t->proc->head)
            return -ESRCH;
        if (p->proc->sid != t->proc->sid)
            return -EPERM;
        if (p->proc->execed)
            return -EACCES;
    }
    if (p->proc->leader)
        return -EPERM;
    if (!pgid)
        pgid = p->proc->pid;
    if ((unsigned)pgid != p->proc->pid) {
        struct task *g = find(pgid, true);
        if (!g || g->proc->sid != t->proc->sid)
            return -EPERM;
    }
    p->proc->pgid = pgid;
    return 0;
}

bool orphaned(unsigned group)
{
    // Re-evaluate live parent links after adoption, setsid and setpgid.
    TASK_EACH(i) {
        struct task *t = processes[i];
        if (!t || t != t->proc->head || !t->proc->refs || t->proc->pgid != group)
            continue;
        struct task *p = t->proc->parent;
        if (p && p != processes[0] && p->proc->refs && p->proc->pgid != group && p->proc->sid == t->proc->sid)
            return false;
    }
    return true;
}

void tty_signal_pgrp(struct tty *tty, int sig)
{
    signal_group(tty->foreground, sig);
}

static void detach_session(struct tty *tty)
{
    for (unsigned i = 0; i < task_end; i++)
        if (processes[i] && processes[i]->proc->ctty == tty)
            processes[i]->proc->ctty = NULL;
    tty->sid = tty->foreground = 0;
}

void tty_release(struct task *t)
{
    struct tty *tty = t->proc->ctty;
    t->proc->ctty = NULL;
    if (!tty || !t->proc->leader)
        return;
    tty_hangup(tty);
}

void tty_hangup(struct tty *tty)
{
    tty_signal_pgrp(tty, 1);
    tty_signal_pgrp(tty, 18);
    detach_session(tty);
    if (!tty->slave || tty->hung)
        tty->generation++;
    wake_all(&tty->writers);
    tty->head = tty->ready = tty->tail;
    tty->literal = false;
    wake_all(&tty->readers);
    edge(&tty->edges[0], POLL_ALL);
    edge(&tty->edges[1], POLL_ALL);
}

long tty_control(struct task *t, struct tty *tty, unsigned cmd, uintptr_t arg)
{
    if (cmd == 0x540e) { // TIOCSCTTY, stealing needs privilege
        if (t->proc->leader && tty->sid == t->proc->sid)
            return 0;
        if (!t->proc->leader || t->proc->ctty || (tty->sid && (arg != 1 || !capable(t, CAP_SYS_ADMIN))))
            return -EPERM;
        if (tty->sid)
            detach_session(tty);
        tty->sid = t->proc->sid;
        tty->foreground = t->proc->pgid;
        t->proc->ctty = tty;
        return 0;
    }
    if (t->proc->ctty != tty)
        return -ENOTTY;
    if (cmd == 0x5422) { // TIOCNOTTY
        if (t->proc->leader) {
            tty_signal_pgrp(tty, 1);
            tty_signal_pgrp(tty, 18);
            detach_session(tty);
        } else
            t->proc->ctty = NULL;
        return 0;
    }
    if (cmd == 0x5410) {
        int id;
        if (copy_from_user(&t->proc->mm->space, &id, arg, sizeof id))
            return -EFAULT;
        if (id < 0)
            return -EINVAL;
        id = pid_in(t, id);
        struct task *g = id ? find(id, true) : NULL;
        if (!g)
            return -ESRCH;
        if (g->proc->sid != t->proc->sid)
            return -EPERM;
        tty->foreground = id;
        wake_all(&tty->readers);
        return 0;
    }
    unsigned value = pid_out(t, cmd == 0x5429 ? tty->sid : tty->foreground);
    return copy_to_user(&t->proc->mm->space, arg, &value, sizeof value);
}

void tty_open(struct task *t, struct file *f)
{
    f->tty_generation = f->tty->generation;
    if (!(f->flags & 0400) && t->proc->leader && !t->proc->ctty && !f->tty->sid)
        tty_control(t, f->tty, 0x540e, 0);
}

int tty_access(struct task *t, struct file *f, bool write)
{
    struct tty *tty = f->tty;
    // System console output survives a session hangup (including init exit).
    if (write && f->tty_generation != tty->generation && same(f->entry->name, "console"))
        return 0;
    if (f->tty_generation != tty->generation)
        return write ? -EIO : 1; // hung up, reads return EOF
    if (t->proc->ctty != tty || t->proc->pgid == tty->foreground ||
        (write && !(tty->attr.local & 0x100))) // TOSTOP
        return 0;
    int sig = write ? 22 : 21;
    if (t->proc->actions[sig].handler == 1 || (t->sigmask & (1UL << (sig - 1))))
        return -EIO;
    if (orphaned(t->proc->pgid))
        return -EIO;
    signal_group(t->proc->pgid, sig);
    t->sleeping = RETRY;
    return -EINTR;
}
