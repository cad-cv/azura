// Futex operations under the kernel lock. futex_call compares and queues without
// scheduling, futex_exit handles robust ownership and clear_child_tid.
#include <kernel/sysno.h>
#include <kernel/ns.h>
#include <kernel/vfs.h>
#include <kernel/user.h>
#include <kernel/boot.h>
#include <kernel/futex.h>

// Waiters by key. A bucket keeps those of one word in the order of the list.
#define BUCKETS (MAX_TASKS / 8)
static struct bucket waiters[BUCKETS];

struct bucket *futex_bucket(struct futex_key k)
{
    return &waiters[((k.root >> 4) + k.addr / 4) * 0x9e3779b97f4a7c15UL % (1UL << 32) * BUCKETS >> 32];
}

// Waiters that move to a word stay in order: each goes behind the last one.
static struct task **relink(struct task *t, struct futex_key k, struct task **behind)
{
    struct wait_queue *q = &futex_bucket(k)->queue;
    t->key = k;
    if (t->queue == q)
        return behind;
    if ((*t->wait_prev = t->wait_next))
        t->wait_next->wait_prev = t->wait_prev;
    behind = behind ? behind : &q->head;
    if ((t->wait_next = *behind))
        t->wait_next->wait_prev = &t->wait_next;
    *behind = t;
    t->wait_prev = behind;
    t->queue = q;
    return &t->wait_next;
}

// Private words are named by address space and address, shared ones by inode
// and offset, since a page of a file can be replaced while someone waits.
static int key(struct task *t, uintptr_t va, bool priv, struct futex_key *k)
{
    if (va & 3)
        return -EINVAL;
    struct space *s = &t->proc->mm->space;
    struct region *r = region_find(s->root, va);
    unsigned word;
    if (!r)
        return -EFAULT;
    bool shared = !priv && (r->flags & R_SHARED);
    *k = shared ? (struct futex_key){(uintptr_t)r->file->node, r->offset + (va - r->start), va} :
                  (struct futex_key){s->root, va, va};
    return copy_from_user(s, &word, va, sizeof word);
}

static int wake(struct futex_key k, unsigned count, unsigned mask,
                struct futex_key *dest, unsigned move)
{
    unsigned n = 0;
    struct task **behind = NULL;
    for (struct task *t = futex_bucket(k)->queue.head, *next; t; t = next) {
        next = t->wait_next;
        if (t->key.root != k.root || t->key.addr != k.addr || !(mask & t->bitset))
            continue;
        if (n < count) {
            cancel_wait(t);
            t->sleeping = NONE;
            t->saved->x[0] = 0;
            task_ready(t);
        } else if (move) {
            behind = relink(t, *dest, behind);
            move--;
        } else
            break;
        n++;
    }
    return n;
}

static long wait_word(struct task *t, uint64_t *a, struct futex_key k, unsigned mask)
{
    uint64_t deadline = 0;
    if (t->deadline) { // restart_syscall keeps the original end
        deadline = t->deadline;
        t->deadline = 0;
        if (deadline <= monotonic_ns())
            return -ETIMEDOUT;
    } else if (a[3]) {
        long ts[2];
        if (copy_from_user(&t->proc->mm->space, ts, a[3], sizeof ts))
            return -EFAULT;
        if (ts[0] < 0 || (unsigned long)ts[1] >= 1000000000)
            return -EINVAL;
        uint64_t now = monotonic_ns();
        deadline = ts[0] > INT64_MAX / 1000000000 ? INT64_MAX :
                   ts[0] * 1000000000UL + ts[1];
        if ((a[1] & 127) == 0)
            deadline += now;
        else if (a[1] & 256) {
            uint64_t off = realtime_offset();
            deadline = deadline > off ? deadline - off : 0;
        }
        if (deadline <= now)
            return -ETIMEDOUT;
    }
    t->key = k;
    t->bitset = mask;
    t->sleeping = FUTEX;
    sleep_on(t, &futex_bucket(k)->queue, deadline);
    t->wall = deadline && (a[1] & 127) && (a[1] & 256);
    return -ETIMEDOUT; // overwritten by wake or interrupt
}

static long wake_op(struct task *t, uint64_t *a, struct futex_key k, struct futex_key dst)
{
    unsigned enc = a[5], op = enc >> 28, cmp = (enc >> 24) & 15;
    int old, arg = (int)(enc << 8) >> 20, val = (int)(enc << 20) >> 20;
    if (cmp > 5 || (op & 7) > 4 || ((op & 8) && (unsigned)arg >= 32))
        return -EINVAL;
    struct space *s = &t->proc->mm->space;
    if (copy_from_user(s, &old, a[4], 4))
        return -EFAULT;
    unsigned b = op & 8 ? 1u << arg : (unsigned)arg;
    for (int again = 1; again;) {
        unsigned result[] = {b, old + b, old | b, old & ~b, old ^ b};
        again = user_cas(s, a[4], (unsigned *)&old, result[op & 7]);
        if (again < 0)
            return -EFAULT;
    }
    bool yes[] = {old == val, old != val, old < val, old <= val, old > val, old >= val};
    int n = wake(k, a[2], ~0u, NULL, 0);
    return n + (yes[cmp] ? wake(dst, a[3], ~0u, NULL, 0) : 0);
}

long futex_call(struct task *t, uint64_t *a)
{
    unsigned op = a[1] & ~384u;
    bool priv = a[1] & 128, wait = op == 0 || op == 9;
    struct futex_key k, dst;
    unsigned mask = op == 9 || op == 10 ? (unsigned)a[5] : ~0u;
    if (!mask)
        return -EINVAL;
    int err = key(t, a[0], priv, &k);
    if (err)
        return err;
    if (wait || op == 4) {
        unsigned word;
        if (copy_from_user(&t->proc->mm->space, &word, a[0], 4))
            return -EFAULT;
        if (word != (unsigned)a[wait ? 2 : 5])
            return -EAGAIN;
        if (wait)
            return wait_word(t, a, k, mask);
    }
    if (op == 1 || op == 10)
        return wake(k, a[2], mask, NULL, 0);
    if (op >= 3 && op <= 5) {
        err = key(t, a[4], priv, &dst);
        if (err)
            return err;
        if (op == 5)
            return wake_op(t, a, k, dst);
        return wake(k, a[2], mask, &dst, a[3]);
    }
    log_probe(SYS_futex, "futex", a[1]);
    return -ENOSYS;
}

static void owner_died(struct task *t, uintptr_t va)
{
    unsigned word;
    struct futex_key k;
    if (key(t, va, false, &k) ||
        copy_from_user(&t->proc->mm->space, &word, va, 4))
        return;
    // A waiter on another CPU can set the waiters bit at any moment.
    int err = 1;
    while (err > 0 && (word & 0x3fffffff) == pid_out(t, t->tid))
        err = user_cas(&t->proc->mm->space, va, &word, (word & 0x80000000) | 0x40000000);
    if (!err)
        wake(k, 1, ~0u, NULL, 0);
}

void futex_exit(struct task *t)
{
    struct space *s = &t->proc->mm->space;
    uintptr_t head[3];
    if (t->robust && !copy_from_user(s, head, t->robust, sizeof head)) {
        uintptr_t p = head[0];
        for (int i = 0; i < 2048 && p && p != t->robust; i++) {
            if (p != head[2])
                owner_died(t, p + head[1]);
            if (copy_from_user(s, &p, p, sizeof p))
                break;
        }
        if (head[2])
            owner_died(t, head[2] + head[1]);
    }
    t->robust = 0;
    struct futex_key k;
    int zero = 0;
    if (t->clear_tid && !key(t, t->clear_tid, false, &k) &&
        !copy_to_user(s, t->clear_tid, &zero, 4))
        wake(k, 1, ~0u, NULL, 0);
    t->cold = 0;
}

static bool cold(struct task *t, uintptr_t va, unsigned need)
{
    return va < USER_TOP && !(user_allows(&t->proc->mm->space, va) & need) &&
           fault_resolve(t, va, need) == FAULT_BLOCKED;
}

// Bring back what futex_exit reads and writes for thread p, t waits for it.
static int prepare(struct task *t, struct task *p)
{
    struct space *s = &t->proc->mm->space;
    uintptr_t head[3];
    if (p->clear_tid && cold(t, p->clear_tid, 2))
        return FAULT_BLOCKED;
    if (!p->robust)
        return 0;
    if (cold(t, p->robust, 1) || cold(t, p->robust + 16, 1))
        return FAULT_BLOCKED;
    if (copy_from_user(s, head, p->robust, sizeof head))
        return 0;
    if (head[2] && cold(t, head[2] + head[1], 2))
        return FAULT_BLOCKED;
    uintptr_t at = head[0];
    for (int i = 0; i < 2048 && at && at != p->robust; i++) {
        if (cold(t, at, 1) || cold(t, at + head[1], 2))
            return FAULT_BLOCKED;
        if (copy_from_user(s, &at, at, sizeof at))
            break;
    }
    return 0;
}

// Memory pressure can drop words in shared file mappings. Call this before the
// thread or its whole group ends, by itself or after a fatal signal.
int futex_prepare(struct task *t, bool group)
{
    int err = prepare(t, t);
    for (unsigned i = 0; !err && group && t->proc->refs > 1 && i < task_end; i++)
        if (processes[i] && processes[i] != t && processes[i]->proc == t->proc && processes[i]->saved)
            err = prepare(t, processes[i]);
    t->cold = 0;
    return err;
}
