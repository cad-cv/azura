// Life of a request: uring_submit builds chains, run executes them, finish
// posts completions, uring_scan retries what uring_wait.c keeps on its list.
// The worker does the same on its own stack, because no submitter may be in the
// kernel when a descriptor becomes ready and a retried file operation may park.
#include <kernel/sysno.h>
#include <kernel/disk.h>
#include <kernel/smp.h>
#include <kernel/signal.h>
#include <kernel/timer.h>
#include <kernel/uring.h>

#define BUDGET 10000000UL // ns under the kernel lock before others get a turn
#define MAX_SPILL 65536
bool uring_kick;
static uint64_t nearest = UINT64_MAX, rest; // next timer, earliest next round
struct process uring_idle = {.fs = &no_fs};
struct task uring_worker = {.proc = &uring_idle, .state = WAITING};

uint64_t uring_now(void)
{
    return monotonic_ns();
}

bool uring_in_worker(void)
{
    return this_cpu()->current == &uring_worker;
}

// Disk waits then protect the process, and user memory belongs to it.
struct image *uring_adopt(struct task *owner)
{
    if (!uring_in_worker())
        return NULL;
    uring_worker.proc = owner->proc;
    return mm_lock(&uring_worker);
}

void uring_disown(struct image *mm)
{
    if (!mm)
        return;
    mm_unlock(mm);
    uring_worker.proc = &uring_idle;
}

// False also when EL0 wrote nonsense.
static bool room(struct ring *r)
{
    return r->cq_tail - __atomic_load_n(uring_word(r, CQ_HEAD), __ATOMIC_ACQUIRE) < r->cq_entries;
}

static bool emit_cqe(struct ring *r, struct cqe c)
{
    if (!room(r))
        return false;
    size_t at = CQES + (r->cq_tail & (r->cq_entries - 1)) * sizeof c;
    memcpy(chunk_fill(r->rings->node, at), &c, sizeof c);
    __atomic_store_n(uring_word(r, CQ_TAIL), ++r->cq_tail, __ATOMIC_RELEASE);
    return true;
}

// NEED_WAKEUP 1 and CQ_OVERFLOW 2.
void uring_flags(struct ring *r)
{
    unsigned flags = (r->spill ? 2 : 0) | ((r->flags & SETUP_SQPOLL) && !r->polling);
    __atomic_store_n(uring_word(r, SQ_FLAGS), flags, __ATOMIC_RELEASE);
}

void uring_flush(struct ring *r)
{
    while (r->spill && emit_cqe(r, r->spill->cqe)) {
        struct overflow *o = r->spill;
        if (!(r->spill = o->next))
            r->spill_end = &r->spill;
        r->spilled--;
        kfree(o);
    }
    uring_flags(r);
}

static void post(struct ring *r, uint64_t data, long res, unsigned flags)
{
    struct cqe c = {data, res, flags};
    if (r->spill || !emit_cqe(r, c)) {
        struct overflow *o = kmalloc(sizeof *o);
        if (o) {
            *o = (struct overflow){NULL, c};
            *r->spill_end = o;
            r->spill_end = &o->next;
            r->spilled++;
            uring_flags(r);
        } else
            *uring_word(r, CQ_OVERFLOW) = ++r->lost;
    }
    if (r->counted)
        r->rescan = true;
    if (r->eventfd && !(__atomic_load_n(uring_word(r, CQ_FLAGS), __ATOMIC_RELAXED) & 1) &&
        (!r->event_async || uring_in_worker())) {
        event_signal(r->eventfd);
        r->eventfd->edges->looped = r->eventfd->edges->in;
    }
    wake_all(&r->wait);
    edge(&r->edges, POLL_IN);
    r->edges.looped = r->edges.in;
}

static void discard(struct request *r)
{
    for (unsigned i = 0; i < 4; i++)
        if (r->stage[i].data && r->stage[i].data != &r->one)
            kfree(r->stage[i].data);
    if (r->counted)
        r->ring->counted--;
    if (r->opening && getfile(r->owner, r->progress) == r->file)
        close_fd(r->owner, r->progress);
    if (r->file)
        uring_put(r->file);
    kfree(r);
}

// Cancel what is left of a chain. A failing request that skips its own
// completion on success also silences its successors, as on Linux.
static void abandon(struct request *r, bool silent, bool publish)
{
    while (r) {
        struct request *next = r->link;
        if (r->timer)
            abandon(r->timer, silent || r->timer->sqe.flags & SKIP_CQE, publish);
        if (r->sqe.opcode != OP_TIMEOUT && r->sqe.opcode != OP_LINK_TIMEOUT)
            r->ring->seq++;
        if (publish && !silent)
            post(r->ring, r->sqe.user_data, r->error ? r->error : -ECANCELED, 0);
        discard(r);
        r = next;
    }
}

static void unit_done(struct ring *ring, bool drain)
{
    ring->started--;
    if (drain)
        ring->draining = false;
    if (ring->deferred.head)
        ring->rescan = true;
}

// Returns the next request of the chain, ready to run.
static struct request *finish(struct request *r, long res)
{
    struct ring *ring = r->ring;
    bool fail = uring_failed(r, res), skip = r->sqe.flags & SKIP_CQE;
    uring_unlink(r);
    if (r->sqe.opcode != OP_TIMEOUT)
        ring->seq++;
    else if (res == -ETIME || !res)
        ring->timeouts++;
    if (!skip || fail)
        post(ring, r->sqe.user_data, res, r->cflags);
    struct request *next = r->link;
    if (!r->timer && next && next->sqe.opcode == OP_LINK_TIMEOUT) { // never armed
        r->timer = next;
        next = next->link;
        r->timer->link = NULL;
    }
    if (r->timer)
        abandon(r->timer, r->timer->sqe.flags & SKIP_CQE, true);
    if (next && fail && !(r->sqe.flags & HARDLINK)) {
        abandon(next, skip, true);
        next = NULL;
    }
    if (next)
        next->drain = r->drain;
    else
        unit_done(ring, r->drain);
    discard(r);
    return next;
}

static void arm(struct request *r, bool park)
{
    struct request *t = r->link;
    if (t && t->sqe.opcode == OP_LINK_TIMEOUT && !r->timer) {
        r->timer = t;
        r->link = t->link;
        t->link = NULL;
        if (!(t->sqe.op_flags & 1)) // relative
            t->deadline += uring_now();
        if (t->deadline < nearest)
            nearest = t->deadline;
    }
    if (r->deadline && r->deadline < nearest)
        nearest = r->deadline;
    if (r->retry && r->retry < nearest)
        nearest = r->retry;
    deadline_add(nearest);
    if (!r->queue)
        uring_append(&r->ring->active, r);
    if (park)
        uring_park(r);
}

// Report one of several completions. With a full ring the request ends, so
// that nobody can pile them up.
static bool more(struct request *r, long res)
{
    struct ring *ring = r->ring;
    if (!r->multi || res == PENDING || ring->spill || !room(ring) || !uring_goes_on(r, res))
        return false;
    ring->seq += r->sqe.opcode != OP_TIMEOUT;
    r->progress = 0;
    r->again = true;
    post(ring, r->sqe.user_data, res, r->cflags | CQE_MORE);
    return true;
}

static void run(struct request *r)
{
    uint64_t start = uring_now();
    while (r) {
        r->running = true;
        long res = uring_issue(r);
        r->running = false;
        if (more(r, res)) {
            if (uring_now() - start > BUDGET) {
                arm(r, false);
                uring_kick = true;
                return;
            }
            continue;
        }
        if (res == PENDING) {
            arm(r, true);
            return;
        }
        r = finish(r, res);
        if (r && uring_now() - start > BUDGET) { // a long chain goes on later
            uring_append(&r->ring->active, r);
            uring_kick = true;
            return;
        }
    }
}

// Start deferred units in order. A draining one waits until it is alone and
// holds back its successors until it is done.
static void pump(struct ring *r)
{
    struct request *u;
    while (!r->draining && (u = r->deferred.head) && !(u->drain && r->started)) {
        uring_unlink(u);
        r->started++;
        r->draining = u->drain;
        run(u);
    }
}

// Retry waiting requests once each. With only set, leave those of other
// processes to the worker, which can stand in for them while it parks. A pass
// of the worker that takes too long goes on where it stopped, or the requests
// at the end of a long list would never get their turn.
void uring_scan(struct ring *r, struct process *only)
{
    static uint64_t turns;
    uint64_t start = uring_now();
    do {
        uint64_t pass = only ? 0 : r->unfinished;
        if (!pass) {
            r->rescan = false;
            pass = ++r->pass;
        } else
            r->rescan = true; // for events since then
        r->unfinished = only ? r->unfinished : 0;
        struct request *q = r->active.head;
        while (q) {
            if (q->pass >= pass || q->running || (only && q->owner->proc != only)) {
                q = q->on[QUEUED].next;
                continue;
            }
            q->pass = pass;
            uint64_t turn = r->scanner = ++turns;
            r->cursor = q->on[QUEUED].next;
            if (q->timer && q->timer->deadline <= uring_now()) {
                struct request *timer = q->timer;
                q->timer = NULL;
                if (!(timer->sqe.flags & SKIP_CQE))
                    post(r, timer->sqe.user_data, -ETIME, 0);
                discard(timer);
                run(finish(q, -ECANCELED));
            } else
                run(q);
            // Another scan may have moved the cursor while this one was parked.
            q = r->scanner == turn ? r->cursor : r->active.head;
            if (uring_now() - start > BUDGET) {
                if (!only)
                    r->unfinished = pass;
                uring_kick = true;
                return;
            }
        }
        pump(r);
    } while (r->rescan && uring_now() - start < BUDGET);
    if (r->rescan)
        uring_kick = true;
}

static bool fetch(struct ring *r, struct sqe *out)
{
    unsigned mask = r->sq_entries - 1, index = r->sq_head & mask;
    if (!(r->flags & SETUP_NO_ARRAY))
        index = __atomic_load_n(uring_word(r, r->array + index * 4), __ATOMIC_RELAXED);
    bool valid = index < r->sq_entries;
    if (valid) // copied once, never read again
        memcpy(out, chunk(r->sqes->node, index * sizeof *out), sizeof *out);
    else
        *uring_word(r, SQ_DROPPED) = ++r->dropped;
    __atomic_store_n(uring_word(r, SQ_HEAD), ++r->sq_head, __ATOMIC_RELEASE);
    return valid;
}

static void start(struct ring *r, struct request *head, bool bad)
{
    if (bad) { // nothing of a chain runs if one part is malformed
        abandon(head, false, true);
    } else if (head->drain || r->deferred.head || r->draining) {
        uring_append(&r->deferred, head);
        pump(r);
    } else {
        r->started++;
        run(head);
    }
}

// Take up to count entries. A bad one ends the batch unless SUBMIT_ALL.
long uring_submit(struct ring *r, struct task *t, unsigned count, bool *yield)
{
    unsigned queued = __atomic_load_n(uring_word(r, SQ_TAIL), __ATOMIC_ACQUIRE) - r->sq_head;
    if (queued > r->sq_entries)
        queued = r->sq_entries;
    if (count > queued)
        count = queued;
    if (r->spilled >= MAX_SPILL)
        return -EBUSY;
    struct request *head = NULL, *tail = NULL;
    bool bad = false;
    long taken = 0;
    uint64_t begun = uring_now();
    while (count--) {
        struct request *q = kmalloc(sizeof *q);
        if (!q) {
            if (!taken)
                taken = -EAGAIN;
            break;
        }
        *q = (struct request){.ring = r, .owner = t};
        if (!fetch(r, &q->sqe)) {
            kfree(q);
            break;
        }
        taken++;
        struct image *mm = uring_adopt(t);
        q->error = uring_prepare(q);
        uring_disown(mm);
        if (!q->error && q->sqe.opcode == OP_LINK_TIMEOUT && (!tail || tail->sqe.opcode == OP_LINK_TIMEOUT))
            q->error = -EINVAL;
        // A chain is read to its end, or its rest would start on its own.
        bool stop = q->error && !(r->flags & SETUP_SUBMIT_ALL) && !(q->sqe.flags & (LINKED | HARDLINK));
        bad |= q->error != 0;
        if (tail)
            tail->link = q;
        else
            head = q;
        head->drain |= !!(q->sqe.flags & DRAIN);
        tail = q;
        if (stop || !(q->sqe.flags & (LINKED | HARDLINK))) {
            start(r, head, bad);
            head = tail = NULL;
            bad = false;
            if (stop)
                break;
            if (count && uring_now() - begun > BUDGET) {
                *yield = true;
                break;
            }
        }
    }
    if (head) // the end of a batch closes its last chain
        start(r, head, bad);
    return taken;
}

static long cancel_in(struct requests *list, enum membership how, struct request *self,
                      bool (*match)(struct request *, struct request *), bool all)
{
    long count = 0;
    for (struct request *q = list->head; q;) {
        if (q == self || q->running || !match(self, q)) {
            q = q->on[how].next;
            continue;
        }
        struct ring *r = q->ring;
        struct request *left = finish(q, -ECANCELED);
        if (left) {
            uring_append(&r->active, left);
            r->rescan = true;
        }
        count++;
        if (!all)
            break;
        q = list->head;
    }
    return count;
}

// Returns how many requests were cancelled. named says that only those with
// the user data self->sqe.addr can match. A hard linked successor goes back to
// the list, since the caller runs on behalf of another request.
long uring_cancel(struct ring *r, struct request *self, bool (*match)(struct request *, struct request *), bool named,
                  bool all)
{
    if (named)
        return cancel_in(uring_bucket(r, self->sqe.addr), NAMED, self, match, all);
    // A completion may wake parked ones, which then are on the other list.
    long count = cancel_in(&r->parked, QUEUED, self, match, all);
    return count && !all ? count : count + cancel_in(&r->active, QUEUED, self, match, all);
}

static void kill_units(struct ring *r, struct task *owner, bool publish)
{
    struct requests *queues[] = {&r->parked, &r->active, &r->deferred};
    for (unsigned i = 0; i < 3; i++)
        for (struct request *q = queues[i]->head, *next; q; q = next) {
            next = q->on[QUEUED].next;
            if ((owner && q->owner != owner) || q->running)
                continue;
            uring_unlink(q);
            if (i < 2)
                unit_done(r, q->drain);
            abandon(q, false, publish);
            if (next && next->queue != queues[i]) // woken by a completion
                next = queues[i]->head;
        }
}

// A thread ends before its process. Another one takes over its requests.
static struct task *heir;
static void hand_over(struct ring *r, struct task *t)
{
    if ((r->flags & SETUP_DEFER) && r->submitter == t)
        return;
    struct requests *queues[] = {&r->parked, &r->active, &r->deferred};
    for (unsigned i = 0; i < 3; i++)
        for (struct request *q = queues[i]->head; q; q = q->on[QUEUED].next)
            for (struct request *l = q->owner == t && !q->running ? q : NULL; l; l = l->link) {
                l->owner = heir;
                if (l->timer)
                    l->timer->owner = heir;
            }
}

static void leave(struct ring *r, struct task *t)
{
    // Threads that go on keep an SQPOLL ring alive without the first one.
    if (r->sq_owner && r->sq_owner->proc == t->proc) {
        if (t->proc->refs > 1)
            return;
        kill_units(r, r->sq_owner, true);
        uring_sq_stop(r);
        r->sq_owner = NULL;
    }
    // With DEFER_TASKRUN nobody is left who could see the completions.
    kill_units(r, t, !((r->flags & SETUP_DEFER) && r->submitter == t));
    if (r->submitter == t)
        r->submitter = &uring_worker; // nobody
    if (r->rescan)
        uring_kick = true;
}

// Visit every ring. Dropped requests may close any of them, so start over
// each time and hold the one at work.
static void sweep(struct task *t, void (*visit)(struct ring *, struct task *))
{
    static uint64_t round;
    round++;
    for (struct ring *r = uring_rings; r;) {
        if (r->swept == round) {
            r = r->next;
            continue;
        }
        r->swept = round;
        struct file *f = r->file;
        f->refs++;
        visit(r, t);
        file_put(f);
        r = uring_rings;
    }
}

// A task takes its requests along when it exits or executes a program.
void uring_exit(struct task *t)
{
    if (uring_rings)
        sweep(t, leave);
}

static void orphan(struct ring *r, struct task *t)
{
    if (!r->sq_owner || r->sq_owner->proc != t->proc)
        return;
    kill_units(r, r->sq_owner, true);
    uring_sq_stop(r);
    r->sq_owner = NULL;
}

void uring_inherit(struct task *t)
{
    heir = NULL;
    for (unsigned i = 0; uring_rings && i < task_end && !heir; i++)
        if (processes[i] && processes[i] != t && processes[i]->proc == t->proc && processes[i]->saved)
            heir = processes[i];
    if (heir)
        sweep(t, hand_over);
}

// The other threads are about to end and their first one gets a new life.
void uring_exec(struct task *t)
{
    if (uring_rings)
        sweep(t, orphan);
}

void uring_drop(struct ring *r)
{
    uring_sq_stop(r);
    kill_units(r, NULL, false);
}

// Is there work for the worker? Checked on every pass through the scheduler.
bool uring_due(void)
{
    if (!uring_armed || disk_owner)
        return false;
    uint64_t now = uring_now();
    return (uring_kick || now >= nearest || uring_sq_due()) && now >= rest;
}

// When uring_due may turn true by itself.
uint64_t uring_next(void)
{
    uint64_t at = uring_kick ? 0 : nearest;
    return !uring_armed ? UINT64_MAX : at > rest ? at : rest;
}

static void work(void)
{
    static uint64_t visit;
    uint64_t begun = uring_now();
    uring_kick = false;
    nearest = UINT64_MAX;
    visit++;
    for (struct ring *r = uring_rings; r;) {
        if (r->visit == visit) {
            r = r->next;
            continue;
        }
        r->visit = visit;
        r->file->refs++;
        uring_sq_run(r);
        uring_scan(r, NULL);
        file_put(r->file);
        r = uring_rings;
    }
    for (struct ring *r = uring_rings; r; r = r->next) {
        if (r->polling && r->until < nearest)
            nearest = r->until;
        for (struct request *q = r->active.head; q; q = q->on[QUEUED].next) {
            if (q->deadline && q->deadline < nearest)
                nearest = q->deadline;
            if (q->retry && q->retry < nearest)
                nearest = q->retry;
            if (q->timer && q->timer->deadline < nearest)
                nearest = q->timer->deadline;
        }
    }
    // After a long round the ordinary tasks run first.
    uint64_t end = uring_now();
    rest = end - begun > BUDGET ? end + BUDGET : 0;
    if (uring_next() > end)
        deadline_add(uring_next());
    scheduler_trap();
    __builtin_unreachable();
}

struct frame *uring_schedule(void)
{
    static _Alignas(16) char stack[32768];
    static struct frame waiting;
    waiting.x[8] = SYS_io_uring_enter;
    uring_worker.saved = &waiting; // what others see while it parks
    struct frame *f = (struct frame *)(stack + sizeof stack) - 1;
    *f = (struct frame){0};
    frame_enter_kernel(f, work, f, false);
    return f;
}
