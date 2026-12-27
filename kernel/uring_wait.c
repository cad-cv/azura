// Where unfinished requests wait. uring_scan retries those in ring->active on
// every pass. A request that only its file can finish is parked on the file's
// edges instead (uring_park) and costs nothing until uring_wake moves it back.
#include <kernel/pipe.h>
#include <kernel/smp.h>
#include <kernel/uring.h>

unsigned uring_armed, uring_loose;

static void add(struct requests *q, struct request *r, enum membership how)
{
    r->on[how] = (struct links){NULL, q->tail};
    *(q->tail ? &q->tail->on[how].next : &q->head) = r;
    q->tail = r;
}

static void take(struct requests *q, struct request *r, enum membership how)
{
    struct links l = r->on[how];
    *(l.prev ? &l.prev->on[how].next : &q->head) = l.next;
    *(l.next ? &l.next->on[how].prev : &q->tail) = l.prev;
}

// Any event may be the one that such a request needs. Timeouts look at the
// clock and at completions, and those scan by themselves.
static bool loose(struct request *r)
{
    return r->queue == &r->ring->active && r->sqe.opcode != OP_TIMEOUT;
}

static void enter(struct requests *q, struct request *r)
{
    add(q, r, QUEUED);
    r->queue = q;
    uring_loose += loose(r);
}

static void leave(struct request *r)
{
    struct ring *ring = r->ring;
    uring_loose -= loose(r);
    if (ring->cursor == r) // of a scan at work
        ring->cursor = r->on[QUEUED].next;
    if (r->queue == &ring->parked)
        take(&r->file->edges->requests, r, SLEEPING);
    take(r->queue, r, QUEUED);
    r->queue = NULL;
}

struct requests *uring_bucket(struct ring *ring, uint64_t data)
{
    return &ring->table[(data * 0x9e3779b97f4a7c15UL >> 32) & ring->table_mask];
}

void uring_append(struct requests *q, struct request *r)
{
    enter(q, r);
    uring_armed++;
    if (q != &r->ring->deferred)
        add(uring_bucket(r->ring, r->sqe.user_data), r, NAMED);
}

void uring_unlink(struct request *r)
{
    if (!r->queue)
        return;
    if (r->queue != &r->ring->deferred)
        take(uring_bucket(r->ring, r->sqe.user_data), r, NAMED);
    leave(r);
    uring_armed--;
}

// A waiting request gets another name.
void uring_rename(struct request *r, uint64_t data)
{
    take(uring_bucket(r->ring, r->sqe.user_data), r, NAMED);
    r->sqe.user_data = data;
    add(uring_bucket(r->ring, data), r, NAMED);
}

// The oldest waiting request that matches, among those with the user data
// self->sqe.addr.
struct request *uring_find(struct ring *ring, struct request *self, bool (*match)(struct request *, struct request *))
{
    struct request *q = uring_bucket(ring, self->sqe.addr)->head;
    while (q && (q == self || !match(self, q)))
        q = q->on[NAMED].next;
    return q;
}

// Whether every change that can finish the request is an event of its file.
// Senders may wait for the other end, and clocks give no event.
static bool parkable(struct request *r)
{
    struct file *f = r->file;
    if (!f || !f->edges || f->uring || r->timer || r->deadline || r->retry || r->opening)
        return false;
    switch (r->sqe.opcode) {
    case OP_POLL_ADD:
    case OP_ACCEPT:
        return true;
    case OP_RECV: case OP_RECVMSG: // MSG_WAITALL may stop halfway
        return !(r->sqe.op_flags & WAITALL);
    case OP_READ: case OP_READV: case OP_READ_FIXED: case OP_READ_MULTI:
        return f->socket || f->counter || (f->pipe && !f->pipe->busy);
    }
    return false;
}

// The last attempt found nothing, and the kernel lock was held since.
void uring_park(struct request *r)
{
    if (!parkable(r))
        return;
    leave(r);
    enter(&r->ring->parked, r);
    add(&r->file->edges->requests, r, SLEEPING);
}

// Have the next scan try it again.
void uring_retry(struct request *r)
{
    if (r->queue == &r->ring->parked) {
        leave(r);
        enter(&r->ring->active, r);
    }
    r->ring->rescan = true;
}

// Something happened to a file. Requests keep their order.
void uring_wake(struct edges *e)
{
    while (e->requests.head)
        uring_retry(e->requests.head);
    uring_kick = true;
}
