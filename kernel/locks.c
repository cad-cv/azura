// Advisory locks on tmpfs.
#include <kernel/sysno.h>
#include <kernel/ns.h>
#include <kernel/vfs.h>

struct record {
    short type, whence;
    long start, len;
    int pid;
};
struct lock {
    struct inode *node;
    struct file *file; // NULL for POSIX
    unsigned pid;
    short type;
    long first, last;
    struct lock *next;
};
static struct lock *locks;
static struct wait_queue changed;

static void remove_lock(struct lock **p)
{
    struct lock *old = *p;
    *p = old->next;
    kfree(old);
    wake_all(&changed);
}

// A final in-flight reference has no closing process.
static bool ends_with(struct lock *l, struct task *t, struct file *f)
{
    return l->file ? !t && l->file == f : t && l->pid == t->proc->pid && f->entry && l->node == f->entry->node;
}

// Only the holder of the kernel lock changes the list.
bool locks_none(struct task *t, struct file *f)
{
    for (struct lock *l = locks; l; l = l->next)
        if (ends_with(l, t, f))
            return false;
    return true;
}

void locks_close(struct task *t, struct file *f)
{
    for (struct lock **p = &locks; *p;) {
        if (ends_with(*p, t, f))
            remove_lock(p);
        else
            p = &(*p)->next;
    }
}

// A process with none has nothing to give up when it closes a file.
bool locks_owned(unsigned pid)
{
    for (struct lock *l = locks; l; l = l->next)
        if (!l->file && l->pid == pid)
            return true;
    return false;
}

static bool same_owner(struct lock *l, struct lock *r)
{
    return l->node == r->node && l->file == r->file && l->pid == r->pid;
}

static bool overlaps(struct lock *l, struct lock *r)
{
    return l->first <= r->last && r->first <= l->last;
}

// At most one existing interval can straddle both ends. Reserve all
// allocations before modifying the list so ENOLCK leaves it intact.
static long replace(struct lock r)
{
    struct lock *split = NULL, *add = NULL;
    for (struct lock *l = locks; l; l = l->next)
        if (same_owner(l, &r) && l->first < r.first && l->last > r.last) {
            split = kmalloc(sizeof *split);
            if (!split)
                return -ENOLCK;
            break;
        }
    if (r.type != 2 && !(add = kmalloc(sizeof *add))) {
        if (split)
            kfree(split);
        return -ENOLCK;
    }
    for (struct lock **p = &locks; *p;) {
        struct lock *l = *p;
        if (same_owner(l, &r) && overlaps(l, &r)) {
            if (l->first < r.first) {
                if (l->last > r.last) {
                    *split = *l;
                    split->first = r.last + 1;
                    l->next = split;
                }
                l->last = r.first - 1;
            } else if (l->last > r.last)
                l->first = r.last + 1;
            else {
                remove_lock(p);
                continue;
            }
        }
        p = &l->next;
    }
    if (add) {
        for (struct lock **p = &locks; *p;) {
            struct lock *l = *p;
            if (same_owner(l, &r) && l->type == r.type &&
                (l->last == r.first - 1 || r.last == l->first - 1)) {
                if (l->first < r.first)
                    r.first = l->first;
                else
                    r.last = l->last;
                remove_lock(p);
            } else
                p = &l->next;
        }
        *add = r;
        add->next = locks;
        locks = add;
    }
    wake_all(&changed);
    return 0;
}

long lock_call(struct task *t, struct file *f, uint64_t *a)
{
    if (f->flags & PATH_ONLY)
        return -EBADF;
    if (!f->entry || TYPE(f->entry) != REG || (f->entry->node->sb->kind != TMPFS && !f->entry->node->ext))
        return -EINVAL;
    struct lock r = {.node = f->entry->node, .last = INT64_MAX};
    struct record rec = {0};
    bool query = false, block;
    if (a[8] == SYS_flock) {
        unsigned op = a[1] & ~4u;
        if (op != 1 && op != 2 && op != 8)
            return -EINVAL;
        block = !(a[1] & 4);
        r.file = f;
        r.type = 2;
        // flock conversion releases the previous lock before waiting.
        for (struct lock *l = locks; l; l = l->next)
            if (same_owner(l, &r)) {
                if (op == (1u << l->type))
                    return 0;
                replace(r);
                break;
            }
        if (op == 8)
            return 0;
        r.type = op - 1;
    } else {
        query = a[1] == 5;
        block = a[1] == 7;
        if (copy_from_user(&t->proc->mm->space, &rec, a[2], sizeof rec))
            return -EFAULT;
        if ((unsigned)rec.whence > 2 || (unsigned)rec.type > (query ? 1u : 2u))
            return -EINVAL;
        r.pid = t->proc->pid;
        r.type = rec.type;
        if (!query && r.type != 2 && (f->flags & 3) == (unsigned)(1 - r.type))
            return -EBADF;
        long base = rec.whence == 2 ? (long)r.node->size : rec.whence ? f->pos : 0;
        if (__builtin_add_overflow(base, rec.start, &r.first))
            return -EOVERFLOW;
        if (r.first < 0)
            return -EINVAL;
        if (rec.len < 0) {
            r.last = r.first - 1;
            r.first += rec.len;
            if (r.first < 0)
                return -EINVAL;
        } else if (rec.len && __builtin_add_overflow(r.first, rec.len - 1, &r.last))
            return -EOVERFLOW;
        if (r.type == 2)
            return replace(r);
    }
    struct lock *hit = NULL;
    for (struct lock *l = locks; l; l = l->next)
        if (l->node == r.node && !!l->file == !!r.file && !same_owner(l, &r) &&
            (l->type || r.type) && overlaps(l, &r) && (!hit || l->first < hit->first))
            hit = l;
    if (query) {
        rec.type = hit ? hit->type : 2;
        if (hit) {
            rec.whence = 0;
            rec.start = hit->first;
            rec.len = hit->last == INT64_MAX ? 0 : hit->last - hit->first + 1;
            rec.pid = pid_out(t, hit->pid);
        }
        return copy_to_user(&t->proc->mm->space, a[2], &rec, sizeof rec) ? -EFAULT : 0;
    }
    if (!hit)
        return replace(r);
    if (!block)
        return -EAGAIN;
    sleep_on(t, &changed, 0);
    return 0;
}
