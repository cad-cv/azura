// Pipe transfers for sharers of the kernel lock. channel.moving lets one CPU at
// a time work on a pipe and its sleepers.
#include <kernel/fast.h>
#include <kernel/pipe.h>
#include <kernel/smp.h>
#include <kernel/uring.h>

static bool hold(struct channel *c)
{
    return !__atomic_exchange_n(&c->moving, 1, __ATOMIC_ACQUIRE);
}

static void let_go(struct channel *c)
{
    __atomic_store_n(&c->moving, 0, __ATOMIC_RELEASE);
}

// Polling tasks, epoll watches and requests hang on the channel as well. Those
// lists change only under the exclusive lock, and so does waking who is there.
bool pipe_calm(struct channel *c, bool write)
{
    return !c->busy && !c->packets && !c->edges.links && !c->edges.watches && !c->edges.requests.head && !uring_loose &&
           (write ? c->readers : c->used || c->writers);
}

// Nothing can move before the other side does something.
static bool stuck(struct channel *c, bool write, size_t len)
{
    size_t room = c->capacity - c->used;
    return pipe_calm(c, write) && (write ? room < (len <= PIPE_ATOMIC ? len : 1) : !c->used);
}

bool pipe_fast(struct space *s, struct file *f, uintptr_t p, size_t len, bool write, long *result)
{
    struct channel *c = f->pipe;
    if (!hold(c))
        return false;
    size_t n = write || len < c->used ? len : c->used;
    bool ok = n && pipe_calm(c, write) && (!write || n <= c->capacity - c->used);
    if (!ok && !(f->flags & NONBLOCK) && stuck(c, write, len))
        this_cpu()->stuck = f;
    for (size_t done = 0; ok && done < n;) {
        size_t pos = (c->head + (write ? c->used : 0) + done) % c->capacity, part = PAGE_SIZE - pos % PAGE_SIZE;
        if (part > n - done)
            part = n - done;
        ok = user_fast(s, p + done, c->pages[pos / PAGE_SIZE] + pos % PAGE_SIZE, part, !write);
        done += part;
    }
    struct task *sleepers = NULL;
    if (ok) {
        if (write)
            c->used += n;
        else
            pipe_drop(c, n);
        sleepers = c->changes.head;
        c->changes.head = NULL;
        pipe_changed(c);
        *result = n;
    }
    let_go(c);
    share_wake(sleepers);
    return ok;
}

// From here on another CPU may wake t and run it, so its frame is complete.
bool pipe_park(struct task *t, struct file *f, bool write, size_t len)
{
    struct channel *c = f->pipe;
    if (!hold(c))
        return false;
    bool sleeps = stuck(c, write, len);
    if (sleeps) {
        t->cpu = NULL;
        sleep_on(t, &c->changes, 0);
    }
    let_go(c);
    return sleeps;
}
