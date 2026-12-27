// Unix98 master/slave lifetime and backpressure.
#include <kernel/tty.h>

static struct tty *pairs[64];

static void changed(struct tty *tty)
{
    wake_all(&tty->writers);
    edge(&tty->edges[0], POLL_ALL);
    edge(&tty->edges[1], POLL_ALL);
}

int pty_open(struct task *t, struct file *f)
{
    struct dentry *d = f->entry;
    if (d->node->device != PTMX) {
        struct tty *tty = d->node->device == PTS ? pairs[d->node->fdnum] : t->proc->ctty;
        if (!tty || tty->hung || (d->node->device == PTS && tty->locked))
            return -EIO;
        f->tty = tty;
        f->edges = &tty->edges[0];
        tty->slaves++;
        tty->opened = true;
        changed(tty);
        return 0;
    }
    unsigned i = 0;
    while (i < 64 && pairs[i])
        i++;
    if (i == 64)
        return -ENOSPC;
    struct dentry *dir = d->parent->children;
    while (dir && !same(dir->name, "pts"))
        dir = dir->next;
    if (!dir)
        return -ENODEV;
    struct tty *tty = kmalloc(sizeof *tty);
    if (!tty)
        return -ENOMEM;
    memset(tty, 0, sizeof *tty);
    tty_defaults(tty);
    char name[] = {'0' + i / 10, '0' + i % 10, 0};
    tty->slave = create(dir, name + (i < 10), CHR | 0620, NULL);
    if (!tty->slave) {
        kfree(tty);
        return -ENOMEM;
    }
    tty->slave->node->device = PTS;
    tty->slave->node->fdnum = tty->index = i;
    tty->slave->node->uid = t->fsuid;
    tty->slave->node->gid = 5; // tty, as with devpts gid=5,mode=620
    f->master = tty->locked = true;
    f->tty = pairs[i] = tty;
    f->edges = &tty->edges[1];
    return 0;
}

void pty_close(struct file *f)
{
    struct tty *tty = f->tty;
    if (f->master) {
        tty->hung = true;
        detach(tty->slave);
        tty_hangup(tty);
    } else
        tty->slaves--;
    changed(tty);
    if (tty->hung && !tty->slaves) {
        pairs[tty->index] = NULL;
        release(tty->slave);
        kfree(tty);
    }
}

static bool writable(struct tty *tty, bool master)
{
    if (!master)
        return tty->out_tail - tty->out_head <= sizeof tty->output - 2;
    return tty->tail - tty->head < sizeof tty->data;
}

int pty_events(struct file *f)
{
    struct tty *tty = f->tty;
    if (tty->hung)
        return 1 | 4 | 8 | 16;
    int mask = writable(tty, f->master) ? 4 : 0;
    if (f->master)
        return mask | (tty->out_tail != tty->out_head) | (tty->opened && !tty->slaves ? 16 : 0);
    return mask | (tty->head != tty->ready);
}

long pty_io(struct task *t, struct file *f, uintptr_t p, size_t len, bool write, bool partial)
{
    struct tty *tty = f->tty;
    struct space *s = &t->proc->mm->space;
    size_t n = 0;
    bool full = !writable(tty, false);
    while (n < len) {
        if (write) {
            if (!writable(tty, f->master))
                break;
            unsigned char c;
            if (copy_from_user(s, &c, p + n, 1))
                return n ? (long)n : -EFAULT;
            if (f->master)
                tty_input_byte(tty, c);
            else
                tty_output(tty, c);
        } else {
            if (tty->out_head == tty->out_tail)
                break;
            unsigned char c = tty->output[tty->out_head % sizeof tty->output];
            if (copy_to_user(s, p + n, &c, 1))
                return n ? (long)n : -EFAULT;
            tty->out_head++;
        }
        n++;
    }
    if (n) {
        // Bytes that moved toward a reader already raised its edge.
        wake_all(&tty->writers);
        if (!write && full && writable(tty, false))
            edge(&tty->edges[0], POLL_OUT);
        return n;
    }
    if (!write && tty->opened && !tty->slaves)
        return -EIO;
    if (partial || (f->flags & NONBLOCK))
        return -EAGAIN;
    sleep_on(t, &tty->writers, 0);
    return 0;
}
