// Futex waits and wakes under a share of the kernel lock. futex_fast does what
// needs no other task on this CPU, futex_shared puts the caller to sleep.
// Timeouts, requeues and FUTEX_WAKE_OP are left to kernel/futex.c.
//
// No wake gets lost: a waiter reads the word and joins the queue inside of the
// bucket lock, and whoever wakes stored to the word before it took that lock.
// If it came first, its release and the acquire of the waiter show the new
// value, otherwise it finds the waiter.
#include <kernel/fast.h>
#include <kernel/futex.h>
#include <kernel/smp.h>
#include <kernel/tasks.h>
#include <kernel/vfs.h>

// Without region_find, which remembers its result.
bool futex_key_fast(struct space *s, uintptr_t va, bool priv, struct futex_key *k)
{
    *k = (struct futex_key){s->root, va, va};
    if (priv)
        return true;
    spin_assert(&layout_of(s->root)->lock); // sharers free regions
    struct region *r = *regions_of(s->root);
    while (r && !(r->root == s->root && va >= r->start && va < r->end))
        r = r->next;
    if (r && (r->flags & R_SHARED))
        *k = (struct futex_key){(uintptr_t)r->file->node, r->offset + (va - r->start), va};
    return r;
}

// Take sleepers off the locked bucket, in the order of the list.
struct task *futex_collect(struct bucket *b, struct futex_key k, unsigned count, unsigned mask, long *n)
{
    struct task *first = NULL, **last = &first;
    *n = 0;
    for (struct task *t = b->queue.head, *next; t && *n < count; t = next) {
        next = t->wait_next;
        if (t->key.root != k.root || t->key.addr != k.addr || !(mask & t->bitset))
            continue;
        if ((*t->wait_prev = next))
            next->wait_prev = t->wait_prev;
        t->wait_next = NULL;
        *last = t;
        last = &t->wait_next;
        t->saved->x[0] = 0;
        t->sleeping = NONE;
        ++*n;
    }
    return first;
}

// Waits that come too late, and wakes. With user set, so it never waits.
bool futex_fast(struct task *t, uint64_t *a)
{
    unsigned op = a[1] & ~384u, count = a[2], mask = op == 10 ? (unsigned)a[5] : ~0u, word;
    struct space *s = &t->proc->mm->space;
    struct futex_key k;
    if ((op != 0 && op != 1 && op != 10) || !mask || (a[0] & 3) || !user_fast(s, a[0], &word, sizeof word, false))
        return false;
    if (op == 0) {
        if (word == count)
            return false;
        a[0] = -EAGAIN;
        return true;
    }
    struct spin *l = &layout_of(s->root)->lock;
    if (!(a[1] & 128) && !spin_try(l, RANK_SPACE))
        return false;
    bool found = futex_key_fast(s, a[0], a[1] & 128, &k);
    if (!(a[1] & 128))
        spin_unlock(l);
    if (!found)
        return false;
    struct bucket *b = futex_bucket(k);
    if (!spin_try(&b->lock, RANK_WAIT))
        return false;
    long n;
    struct task *sleepers = futex_collect(b, k, count, mask, &n);
    spin_unlock(&b->lock);
    share_wake(sleepers);
    a[0] = n;
    return true;
}

enum share futex_shared(struct task *t, struct frame *f)
{
    uint64_t *a = f->x;
    unsigned op = a[1] & ~384u, mask = op == 9 || op == 10 ? (unsigned)a[5] : ~0u, word;
    bool wait = op == 0 || op == 9;
    struct space *s = &t->proc->mm->space;
    struct futex_key k;
    if ((!wait && op != 1 && op != 10) || !mask || (a[0] & 3) || (wait && a[3]))
        return SHARE_LEAVE;
    space_lock(s);
    if (!user_fast(s, a[0], &word, sizeof word, false) || !futex_key_fast(s, a[0], a[1] & 128, &k)) {
        space_unlock(s);
        return SHARE_LEAVE;
    }
    struct bucket *b = futex_bucket(k);
    spin_lock(&b->lock, RANK_WAIT);
    if (!wait) {
        long n;
        struct task *sleepers = futex_collect(b, k, a[2], mask, &n);
        spin_unlock(&b->lock);
        space_unlock(s);
        share_wake(sleepers);
        a[0] = n;
        return SHARE_DONE;
    }
    bool same = user_fast(s, a[0], &word, sizeof word, false) && word == (unsigned)a[2];
    space_unlock(s);
    if (!same) {
        spin_unlock(&b->lock);
        a[0] = -EAGAIN;
        return SHARE_DONE;
    }
    t->trace.x0 = a[0];
    a[0] = -ETIMEDOUT; // whoever wakes or interrupts the task replaces it
    t->key = k;
    t->bitset = mask;
    t->bad_buffer = false;
    t->saved = f;
    t->sleeping = FUTEX;
    share_charge(this_cpu(), t);
    t->cpu = NULL;
    sleep_on(t, &b->queue, 0);
    spin_unlock(&b->lock); // from here on it may run elsewhere
    return share_switch(NULL, false);
}
