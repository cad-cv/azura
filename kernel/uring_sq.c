// Submission polling. The worker takes requests of an SQPOLL ring on behalf of
// the process that made it. Idle CPUs watch the tails without the kernel lock
// (uring_noticed), all others on their way through the scheduler (uring_sq_due).
#include <kernel/smp.h>
#include <kernel/uring.h>

// A ring without a slot asks for a wakeup after every batch.
#define WATCHES 16
static struct watch { const unsigned *tail; unsigned seen; } watches[WATCHES];
static unsigned watching, claimed;

// Never waits for the lock. A stale tail points at a page that is somewhere
// else by now, which is harmless to read.
static bool changed(void)
{
    for (unsigned i = 0; i < WATCHES; i++) {
        const unsigned *tail = __atomic_load_n(&watches[i].tail, __ATOMIC_ACQUIRE);
        if (tail && __atomic_load_n(tail, __ATOMIC_RELAXED) != __atomic_load_n(&watches[i].seen, __ATOMIC_RELAXED))
            return true;
    }
    return false;
}

bool uring_sq_due(void)
{
    return watching && changed();
}

bool uring_watching(void)
{
    return __atomic_load_n(&watching, __ATOMIC_RELAXED);
}

// One idle CPU at a time goes and gets the worker.
bool uring_noticed(void)
{
    return uring_watching() && changed() && !__atomic_exchange_n(&claimed, 1, __ATOMIC_ACQ_REL);
}

static struct watch *watch_of(struct ring *r)
{
    const unsigned *tail = uring_word(r, SQ_TAIL);
    for (unsigned i = 0; i < WATCHES; i++)
        if (watches[i].tail == tail)
            return &watches[i];
    return NULL;
}

static void watch(struct ring *r)
{
    for (unsigned i = 0; i < WATCHES; i++)
        if (!watches[i].tail) {
            __atomic_store_n(&watches[i].seen, r->sq_head, __ATOMIC_RELAXED);
            __atomic_store_n(&watches[i].tail, uring_word(r, SQ_TAIL), __ATOMIC_RELEASE);
            __atomic_store_n(&watching, watching + 1, __ATOMIC_RELEASE);
            return;
        }
}

static void rest(struct ring *r)
{
    struct watch *w = watch_of(r);
    if (w) {
        __atomic_store_n(&w->tail, NULL, __ATOMIC_RELEASE);
        __atomic_store_n(&watching, watching - 1, __ATOMIC_RELEASE);
    }
    r->polling = false;
    uring_armed--;
}

void uring_sq_wake(struct ring *r)
{
    if (r->sq_dead)
        return;
    r->until = uring_now() + r->idle;
    if (!r->polling) {
        r->polling = true;
        uring_armed++;
        watch(r);
        uring_flags(r);
    }
    uring_kick = true; // also sets the time of the next look
}

// Called by the worker for every ring.
void uring_sq_run(struct ring *r)
{
    if (!r->polling)
        return;
    struct watch *w = watch_of(r);
    unsigned tail = __atomic_load_n(uring_word(r, SQ_TAIL), __ATOMIC_ACQUIRE);
    if (w)
        __atomic_store_n(&w->seen, tail, __ATOMIC_RELAXED);
    __atomic_store_n(&claimed, 0, __ATOMIC_RELEASE);
    if (tail != r->sq_head) {
        bool yield = false;
        if (uring_submit(r, r->sq_owner, r->sq_entries, &yield) > 0) {
            r->until = uring_now() + r->idle;
            wake_all(&r->wait); // IORING_ENTER_SQ_WAIT
        }
        if (yield)
            uring_kick = true;
    }
    if (!r->polling || (w && uring_now() < r->until)) // the process may have died meanwhile
        return;
    rest(r);
    uring_flags(r);
    // EL0 stores the tail and then looks at the flag.
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(uring_word(r, SQ_TAIL), __ATOMIC_ACQUIRE) != tail)
        uring_sq_wake(r);
}

// The process ended or executes another program, or nobody has the ring open.
void uring_sq_stop(struct ring *r)
{
    if (!(r->flags & SETUP_SQPOLL) || r->sq_dead)
        return;
    r->sq_dead = true;
    if (r->polling)
        rest(r);
    wake_all(&r->wait);
}
