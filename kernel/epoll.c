// Nested epoll sets. epoll_control edits a set, epoll_scan delivers events and
// epoll_ready lets poll and outer sets see one.
#include "epoll.h"
#include <kernel/sysno.h>
#include <kernel/anonfd.h>
#include <kernel/fast.h>
#include <kernel/uring.h>

#define EXCLUSIVE (1u << 28)
#define WAKEUP (1u << 29)
#define ONESHOT (1u << 30)
#define EDGE (1u << 31)
#define CONTROL (EXCLUSIVE | WAKEUP | ONESHOT | EDGE)
#define NESTS 4 // links between sets, as on Linux

static unsigned pass;

static void queue(struct watch *w)
{
    struct epoll *ep = w->ep;
    if (w->queued)
        return;
    w->after = NULL;
    w->before = ep->last;
    *(ep->last ? &ep->last->after : &ep->first) = w;
    ep->last = w;
    w->queued = true;
    ep->queued++;
}

static void unqueue(struct watch *w)
{
    struct epoll *ep = w->ep;
    if (!w->queued)
        return;
    *(w->before ? &w->before->after : &ep->first) = w->after;
    *(w->after ? &w->after->before : &ep->last) = w->before;
    w->queued = false;
    ep->queued--;
}

// Whether a watch is ready may depend on who asks, for a signalfd and for a
// set that could hold one. An idle answer says nothing about the next caller.
static bool personal(struct watch *w)
{
    return w->file->ep || (w->file->ops && w->file->ops->personal);
}

// No sleepers, outer sets, poll links or io_uring work to wake.
static bool quiet(struct epoll *ep)
{
    return !ep->sleepers.head && !ep->edges.watches && !ep->edges.links && !ep->edges.requests.head;
}

bool edge_quiet(struct edges *e)
{
    if (e->links || e->requests.head || uring_loose)
        return false;
    for (struct watch *w = e->watches; w; w = w->next)
        if (!w->off && !quiet(w->ep))
            return false;
    return true;
}

// Sleepers and the sets around it look again. Nesting is limited to NESTS.
static void notify(struct edges *e)
{
    edges_wake(e);
    for (struct watch *w = e->watches; w; w = w->next) {
        if (w->off)
            continue;
        queue(w);
        wake_all(&w->ep->sleepers);
        notify(&w->ep->edges);
    }
}

void edge(struct edges *e, unsigned events)
{
    e->in += !!(events & POLL_IN);
    e->out += !!(events & POLL_OUT);
    e->hup += !!(events & (POLL_ERR | POLL_HUP));
    notify(e);
}

void epoll_pass(void) { pass++; }

static unsigned total(struct edges *e) { return e->in + e->out + e->hup; }

static unsigned count(struct watch *w)
{
    struct edges *e = w->file->edges;
    return e->hup + (w->event.events & ~CONTROL & ~POLL_WRITES ? e->in : 0) +
           (w->event.events & POLL_WRITES ? e->out : 0);
}

static void drop(struct watch *w)
{
    struct edges *e = w->file->edges;
    struct watch **link = &w->ep->table[w->fd];
    while (*link != w)
        link = &(*link)->chain;
    *link = w->chain;
    if ((*w->prev = w->next))
        w->next->prev = w->prev;
    unqueue(w);
    w->ep->watches--;
    w->ep->exclusive -= !!(w->event.events & EXCLUSIVE);
    w->ep->simple -= w->file->counter || w->file->pipe;
    if (e->owner == w) {
        // Other exclusive sets may take over the event.
        e->owner = NULL;
        notify(e);
    }
    kfree(w);
}

void epoll_close(struct file *f)
{
    if (!f->edges)
        return;
    for (struct watch *w = f->edges->watches, *next; w; w = next) {
        next = w->next;
        if (w->file == f)
            drop(w);
    }
    edges_leave(f);
    if (!f->ep)
        return;
    for (unsigned i = 0; f->ep->watches; i++)
        while (f->ep->table[i])
            drop(f->ep->table[i]);
    wake_all(&f->ep->sleepers); // they look the descriptor up again
    kfree(f->ep);
    f->ep = NULL;
}

static unsigned pending(struct watch *w)
{
    if (w->off)
        return 0;
    // Also updates the edges of a nested set.
    unsigned events = poll_events(w->file) & (w->event.events | POLL_ERR | POLL_HUP) & ~CONTROL;
    struct edges *e = w->file->edges;
    if ((w->event.events & EDGE) && w->seen == count(w))
        return 0;
    if ((w->event.events & EXCLUSIVE) && e->owner && e->owner != w && e->owned == total(e))
        return 0;
    return events;
}

int epoll_ready(struct epoll *ep)
{
    if (ep->pass != pass) {
        ep->pass = pass;
        ep->ready = false;
        for (struct watch *w = ep->first, *next; w; w = next) {
            next = w->after;
            if (!pending(w)) {
                if (!personal(w))
                    unqueue(w);
                continue;
            }
            ep->ready = true;
            unsigned current = count(w);
            if (w->told != current) {
                w->told = current;
                ep->edges.in++;
                if (w->file->edges->looped == w->file->edges->in)
                    ep->edges.looped = ep->edges.in;
            }
        }
    }
    return ep->ready ? POLL_IN : 0;
}

// Candidates come in turn. One that stays ready goes behind the others.
static inline int scan(struct epoll *ep, struct task *t, uintptr_t dest, int max, bool fast)
{
    int n = 0;
    if (!fast)
        epoll_pass();
    for (unsigned left = ep->queued; left && n < max; left--) {
        struct watch *w = ep->first;
        struct event e = {.events = pending(w), .data = w->event.data};
        if (e.events) {
            uintptr_t at = dest + n * sizeof e;
            struct space *s = &t->proc->mm->space;
            if (fast ? !user_fast(s, at, &e, sizeof e, true) : copy_to_user(s, at, &e, sizeof e))
                return n ? n : -EFAULT;
            n++;
            w->seen = count(w);
            w->off = w->event.events & ONESHOT;
            if (w->event.events & EXCLUSIVE) {
                w->file->edges->owner = w;
                w->file->edges->owned = total(w->file->edges);
            }
        }
        bool keep = !w->off && ((!fast && personal(w)) || (e.events && !(w->event.events & EDGE)));
        if (!keep)
            unqueue(w);
        else if (w->after) {
            unqueue(w);
            queue(w);
        }
    }
    return n;
}

int epoll_scan(struct epoll *ep, struct task *t, uintptr_t dest, int max)
{
    return scan(ep, t, dest, max, false);
}

void epoll_sleep(struct epoll *ep, struct task *t, uint64_t deadline)
{
    sleep_on(t, &ep->sleepers, deadline);
}

// Links below ep. Sets found on the way carry the current pass.
static unsigned below(struct epoll *ep)
{
    if (ep->pass == pass)
        return ep->depth;
    ep->pass = pass;
    ep->depth = 0;
    for (unsigned i = 0; i < NFILE; i++)
        for (struct watch *w = ep->table[i]; w; w = w->chain)
            if (w->file->ep) {
                unsigned n = 1 + below(w->file->ep);
                ep->depth = n > ep->depth ? n : ep->depth;
            }
    return ep->depth;
}

static unsigned above(struct epoll *ep)
{
    if (ep->pass == pass)
        return ep->depth;
    ep->pass = pass;
    ep->depth = 0;
    for (struct watch *w = ep->edges.watches; w; w = w->next) {
        unsigned n = 1 + above(w->ep);
        ep->depth = n > ep->depth ? n : ep->depth;
    }
    return ep->depth;
}

static bool loops(struct epoll *outer, struct epoll *inner)
{
    epoll_pass();
    unsigned links = 1 + below(inner);
    if (outer->pass == pass)
        return true;
    epoll_pass();
    return links + above(outer) > NESTS;
}

static int epoll_new(struct task *t, unsigned flags)
{
    if (flags & ~CLOEXEC)
        return -EINVAL;
    int fd = install(t, NULL, flags | 2);
    if (fd < 0)
        return fd;
    struct epoll *ep = kmalloc(sizeof *ep);
    if (!ep) {
        close_fd(t, fd);
        return -ENOMEM;
    }
    memset(ep, 0, sizeof *ep);
    struct file *f = getfile(t, fd);
    f->ep = ep;
    f->edges = &ep->edges;
    return fd;
}

static inline long control(struct task *t, uint64_t *a, struct file *f)
{
    bool fast = f != NULL; // quick MOD already looked up the set
    int op = fast ? 3 : (int)a[1];
    struct event event = {0};
    struct space *s = &t->proc->mm->space;
    if (op != 2 && (fast ? !user_fast(s, a[3], &event, sizeof event, false) :
                    copy_from_user(s, &event, a[3], sizeof event)))
        return -EFAULT;
    unsigned fd = a[2]; // the table index, so never a number beyond it
    if (!fast)
        f = getfile(t, a[0]);
    struct file *target = fd < NFILE ? getfile(t, fd) : NULL;
    if (!f || !target || ((f->flags | target->flags) & PATH_ONLY))
        return -EBADF;
    if (!target->edges)
        return -EPERM;
    if (!f->ep || f == target)
        return -EINVAL;
    if (op != 2 && (event.events & EXCLUSIVE) &&
        (op == 3 || target->ep || (event.events & ~(POLL_IN | POLL_OUT | POLL_ERR | POLL_HUP |
                                                    WAKEUP | EDGE | EXCLUSIVE))))
        return -EINVAL;
    if (op == 1 && target->ep && loops(f->ep, target->ep))
        return -ELOOP;
    struct epoll *ep = f->ep;
    if (fast && (!quiet(ep) || uring_loose))
        return -EAGAIN; // retry with the full frame
    struct watch *w = ep->table[fd];
    while (w && w->file != target)
        w = w->chain;
    if (op < 1 || op > 3)
        return -EINVAL;
    if (op == 1 && w)
        return -EEXIST;
    if (op != 1 && !w)
        return -ENOENT;
    if (op == 2) {
        drop(w);
        return 0;
    }
    if (w && (w->event.events & EXCLUSIVE))
        return -EINVAL;
    if (!w) {
        if (ep->watches >= NFILE)
            return -ENOSPC;
        w = kmalloc(sizeof *w);
        if (!w)
            return -ENOMEM;
        struct edges *e = target->edges;
        *w = (struct watch){.next = e->watches, .prev = &e->watches, .chain = ep->table[fd],
                            .ep = ep, .file = target, .fd = fd};
        if (e->watches)
            e->watches->prev = &w->next;
        e->watches = ep->table[fd] = w;
        ep->watches++;
        ep->exclusive += !!(event.events & EXCLUSIVE);
        ep->simple += target->counter || target->pipe;
    }
    w->event = event;
    w->off = false;
    // A condition that already holds counts as a first edge.
    w->seen = w->told = count(w) - 1;
    // Idle counters will signal their next change. Keep existing positions.
    if (!w->queued && (!target->counter || (poll_events(target) & event.events)))
        queue(w);
    if (!fast) {
        wake_all(&ep->sleepers);
        notify(&ep->edges);
    }
    return 0;
}

long epoll_control(struct task *t, uint64_t *a)
{
    return a[8] == SYS_epoll_create1 ? epoll_new(t, a[0]) : control(t, a, NULL);
}

static inline bool quick(struct task *t, uint64_t *a, struct file *f)
{
    if ((int)a[0] < 0 || !f || !f->ep || t->temporary || t->wake || uring_armed)
        return false;
    if (a[8] == SYS_epoll_ctl) {
        if ((int)a[1] != 3 || control(t, a, f))
            return false;
        a[0] = 0;
        return true;
    }
    int max = a[2];
    // Stay within one page. After the first copy no later copy can fault.
    if (a[4] || max <= 0 || (size_t)max > (PAGE_SIZE - a[1] % PAGE_SIZE) / sizeof(struct event))
        return false;
    if (f->ep->simple != f->ep->watches)
        return false;
    int n = scan(f->ep, t, a[1], max, true);
    if (n < 0 || (!n && (int)a[3]))
        return false; // only stale candidates could have been removed
    a[0] = n;
    return true;
}

bool epoll_fast(struct task *t, uint64_t *a)
{
    return quick(t, a, getfile(t, a[0]));
}

// A share pins both descriptions and the watch graph. Only ordinary
// dispatch assigns an exclusive owner shared by different sets. Watched
// pipes cannot move under a share (pipe_calm), counters take our lock.
bool epoll_shared(struct task *t, uint64_t *a)
{
    struct file *f = getfile(t, a[0]);
    struct epoll *ep = f && (int)a[0] >= 0 ? f->ep : NULL;
    if (!ep || (a[8] == SYS_epoll_pwait && ep->exclusive) || !spin_try(&ep->lock, RANK_POLL))
        return false;
    bool done = quick(t, a, f);
    spin_unlock(&ep->lock);
    return done;
}
