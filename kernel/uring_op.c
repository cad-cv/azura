// io_uring operations. uring_prepare validates and copies arguments,
// uring_issue runs one attempt as the ordinary system call on a stand-in
// task that never sleeps. LENT names the request's file in those calls.
#include <kernel/sysno.h>
#include <kernel/disk.h>
#include <kernel/driver.h>
#include <kernel/pipe.h>
#include <kernel/signal.h>
#include <kernel/smp.h>
#include <kernel/uring.h>

enum { FILE_OP = 1, KNOWN = 2 };
static const uint8_t kinds[OP_LAST] = {
    [OP_NOP] = KNOWN, [OP_READV] = 3, [OP_WRITEV] = 3, [OP_FSYNC] = 3, [OP_READ_FIXED] = 3,
    [OP_WRITE_FIXED] = 3, [OP_POLL_ADD] = 3, [OP_POLL_REMOVE] = KNOWN, [OP_SYNC_RANGE] = 3, [OP_SENDMSG] = 3,
    [OP_RECVMSG] = 3, [OP_TIMEOUT] = KNOWN, [OP_TIMEOUT_REMOVE] = KNOWN, [OP_ACCEPT] = 3,
    [OP_CANCEL] = KNOWN, [OP_LINK_TIMEOUT] = KNOWN, [OP_CONNECT] = 3, [OP_FALLOCATE] = 3,
    [OP_OPENAT] = KNOWN, [OP_CLOSE] = KNOWN, [OP_FILES_UPDATE] = KNOWN, [OP_STATX] = KNOWN,
    [OP_READ] = 3, [OP_WRITE] = 3, [OP_FADVISE] = 3, [OP_MADVISE] = KNOWN, [OP_SEND] = 3,
    [OP_RECV] = 3, [OP_EPOLL_CTL] = KNOWN, [OP_SHUTDOWN] = 3, [OP_RENAMEAT] = KNOWN,
    [OP_UNLINKAT] = KNOWN, [OP_MKDIRAT] = KNOWN, [OP_SYMLINKAT] = KNOWN, [OP_LINKAT] = KNOWN,
    [OP_SOCKET] = KNOWN, [OP_PROVIDE] = KNOWN, [OP_REMOVE] = KNOWN, [OP_READ_MULTI] = 3,
};

bool uring_supported(unsigned op)
{
    return op < OP_LAST && kinds[op];
}

bool uring_takes_file(unsigned op)
{
    return kinds[op] & FILE_OP;
}

bool uring_transfers(unsigned op)
{
    return op == OP_READ || op == OP_WRITE || op == OP_READ_MULTI || op == OP_READV || op == OP_WRITEV ||
           op == OP_READ_FIXED || op == OP_WRITE_FIXED;
}

static bool sends(unsigned op)
{
    return op == OP_SEND || op == OP_RECV || op == OP_SENDMSG || op == OP_RECVMSG;
}

bool uring_failed(struct request *r, long res)
{
    unsigned op = r->sqe.opcode;
    if (res < 0)
        return !(op == OP_TIMEOUT && res == -ETIME && (r->sqe.op_flags & 32)); // ETIME_SUCCESS
    return (uring_transfers(op) || ((op == OP_SEND || op == OP_RECV) && (r->sqe.op_flags & WAITALL))) &&
           (uint64_t)res != r->expect;
}

static bool same_data(struct request *self, struct request *q)
{
    return q->sqe.user_data == self->sqe.addr;
}

static bool same_poll(struct request *self, struct request *q)
{
    return q->sqe.opcode == OP_POLL_ADD && same_data(self, q);
}

static bool same_timeout(struct request *self, struct request *q)
{
    return q->sqe.opcode == OP_TIMEOUT && same_data(self, q);
}

// ALL 1, FD 2, ANY 4, FD_FIXED 8, USERDATA 16 and OP 32.
static bool selected(struct request *self, struct request *q)
{
    unsigned f = self->sqe.op_flags;
    if (f & 4)
        return true;
    if ((f & 2) && q->file != self->file)
        return false;
    if ((f & 32) && q->sqe.opcode != self->sqe.len)
        return false;
    return ((f & (2 | 32)) && !(f & 16)) || same_data(self, q);
}

static struct file *find(struct request *r, bool fixed)
{
    struct ring *ring = r->ring;
    unsigned fd = r->sqe.fd;
    struct file *f = !fixed ? getfile(r->owner, fd) : fd < ring->nfiles ? ring->files[fd] : NULL;
    if (f)
        f->refs++;
    return f;
}

static long cancel(struct request *r)
{
    unsigned f = r->sqe.op_flags;
    if ((f & 2) && !(r->file = find(r, f & 8)))
        return -EBADF;
    bool named = !(f & 4) && (!(f & (2 | 32)) || (f & 16));
    long n = uring_cancel(r->ring, r, selected, named, f & (1 | 4));
    return f & (1 | 4) ? n : n ? 0 : -ENOENT;
}

// OP_POLL_REMOVE with flags changes the events or the user data instead.
static long poll_update(struct request *r)
{
    struct sqe *new = &r->sqe;
    if (!new->len)
        return uring_cancel(r->ring, r, same_poll, true, false) ? 0 : -ENOENT;
    struct request *q = uring_find(r->ring, r, same_poll);
    if (!q)
        return -ENOENT;
    if (new->len & 2) {
        q->sqe.op_flags = new->op_flags;
        q->multi = new->len & 1;
        q->begun = false; // look at the level again
    }
    if (new->len & 4)
        uring_rename(q, new->off);
    uring_retry(q);
    return 0;
}

// A multishot poll reports the first level, then every event after it.
static long poll_request(struct request *r)
{
    unsigned want = r->sqe.op_flags | POLL_ERR | POLL_HUP;
    struct edges *e = r->file->edges;
    int hit = poll_file(r->owner, r->file); // also counts events inside an epoll set
    unsigned seen = e ? (want & (POLL_IN | POLL_RDNORM | POLL_PRI | RDHUP) ? e->in : 0) +
                        (want & POLL_WRITES ? e->out : 0) + e->hup : 0;
    if (r->multi && r->begun && seen == r->seen)
        return PENDING;
    r->seen = seen;
    hit &= want;
    // A completion that causes the next one would never come to an end.
    if (hit && e && e->looped && e->looped == e->in)
        r->multi = false;
    return hit ? hit : PENDING;
}

// Whether a multishot request stays after a completion with this result.
bool uring_goes_on(struct request *r, long res)
{
    if (!r->multi)
        return false;
    switch (r->sqe.opcode) {
    case OP_ACCEPT: return res >= 0;
    case OP_TIMEOUT:
        if (res != -ETIME || r->sqe.off == 1)
            return false;
        r->sqe.off -= r->sqe.off != 0;
        r->deadline += r->interval;
        return true;
    default: return res > 0;
    }
}

static long timeout_remove(struct request *r)
{
    unsigned f = r->sqe.op_flags;
    if (!f)
        return uring_cancel(r->ring, r, same_timeout, true, false) ? 0 : -ENOENT;
    uint64_t when = r->deadline + (f & 1 ? 0 : uring_now());
    for (struct request *q = r->ring->active.head; q; q = q->on[QUEUED].next) {
        struct request *target = f & 16 ? q->timer : q;
        if (!target || (!(f & 16) && target->sqe.opcode != OP_TIMEOUT) || !same_data(r, target))
            continue;
        target->deadline = when;
        uring_kick = true; // the worker looks for the next timer
        return 0;
    }
    return -ENOENT;
}

static long timeout(struct request *r)
{
    struct ring *ring = r->ring;
    if (!r->begun) {
        if (!(r->sqe.op_flags & 1))
            r->deadline += uring_now();
        if (r->sqe.off && !r->multi) {
            r->target = ring->seq;
            r->counted = true;
            ring->counted++;
        }
    }
    if (r->counted && ring->seq - r->target >= (unsigned)r->sqe.off)
        return 0;
    return uring_now() >= r->deadline ? -ETIME : PENDING;
}

static bool regular(struct file *f)
{
    return f->entry && (TYPE(f->entry) == REG || f->entry->node->device == VDA);
}

// A USB disk without the volume sleeps and replays, which a stand-in cannot.
static bool raw_disk(struct file *f)
{
    return f->entry && cdev_seekable(f->entry->node);
}

static bool waits(struct file *f)
{
    return f && (f->pipe || f->socket || f->counter || f->ops || f->notify || f->tty ||
                 (f->entry && (f->entry->node->device == EVDEV || f->entry->node->device == CDEV)));
}

static long transfer(struct request *r, struct task *t)
{
    struct sqe *q = &r->sqe;
    bool write = q->opcode == OP_WRITE || q->opcode == OP_WRITEV || q->opcode == OP_WRITE_FIXED;
    bool vector = !r->selected && (q->opcode == OP_READV || q->opcode == OP_WRITEV);
    if (q->opcode == OP_READ_FIXED || q->opcode == OP_WRITE_FIXED) {
        struct ring *ring = r->ring;
        if (q->buf_index >= ring->nbuffers || ring->buffer_owner != t->proc)
            return -EFAULT;
        struct vector b = ring->buffers[q->buf_index];
        if (q->addr < b.base || q->addr - b.base > b.len || q->len > b.len - (q->addr - b.base))
            return -EFAULT;
    }
    if (raw_disk(r->file))
        return -EOPNOTSUPP;
    // Descriptors without positions ignore the offset.
    uint64_t a[9] = {LENT, vector ? q->addr : STAGED, vector ? q->len : 1,
                     regular(r->file) ? q->off : -1UL, 0, q->op_flags, [8] = write ? SYS_pwritev2 : SYS_preadv2};
    return files_call(t, a);
}

// Part of a transfer is done. Step over it.
static void advance(struct vector *v, size_t n)
{
    for (; n; v++) {
        size_t part = n < v->len ? n : v->len;
        v->base += part;
        v->len -= part;
        n -= part;
    }
}

// What a multishot recvmsg puts before the name, control data and payload.
struct prefix { unsigned namelen, space, payload, flags; };

static size_t reserved(struct request *r)
{
    return r->multi ? sizeof(struct prefix) + (size_t)r->asked.namelen + r->asked.space : 0;
}

// The header of a message that goes into a provided buffer.
static int message_in(struct request *r)
{
    struct msg *h = r->stage[0].data;
    *h = r->asked;
    h->iov = STAGED;
    h->count = 1;
    size_t before = reserved(r);
    if (r->one.len < before)
        return -EFAULT;
    if (r->multi) {
        h->name = h->namelen ? r->one.base + sizeof(struct prefix) : 0;
        h->control = h->space ? r->one.base + sizeof(struct prefix) + h->namelen : 0;
        r->one.base += before;
        r->one.len -= before;
    }
    return 0;
}

static long message_out(struct request *r, long n)
{
    const struct msg *h = r->stage[0].data;
    struct space *s = &r->owner->proc->mm->space;
    uintptr_t at = r->sqe.addr;
    if (r->multi) {
        struct prefix p = {h->namelen, h->space, n, h->flags};
        size_t before = reserved(r);
        return copy_to_user(s, r->one.base - before, &p, sizeof p) ? -EFAULT :
               (long)(before + ((size_t)n < r->one.len ? (size_t)n : r->one.len));
    }
    return copy_to_user(s, at + offsetof(struct msg, namelen), &h->namelen, 4) ||
           copy_to_user(s, at + offsetof(struct msg, space), &h->space, 8) ||
           copy_to_user(s, at + offsetof(struct msg, flags), &h->flags, 4) ? -EFAULT : n;
}

static long message(struct request *r, struct task *t)
{
    struct sqe *q = &r->sqe;
    if (!r->file->socket)
        return -ENOTSOCK;
    unsigned flags = (q->op_flags & ~WAITALL) | DONTWAIT | NOSIGNAL;
    if (q->opcode == OP_SENDMSG || q->opcode == OP_RECVMSG) {
        uint64_t a[9] = {LENT, r->selected ? HEADER : q->addr,
                         flags, [8] = q->opcode == OP_SENDMSG ? SYS_sendmsg : SYS_recvmsg};
        long n = unix_call(t, a);
        if (!r->selected && (q->op_flags & WAITALL) && !(q->op_flags & PEEK) && r->file->socket->type == STREAM) {
            if (n > 0) {
                advance(r->stage[1].data, n);
                if ((r->progress += n) < r->expect) {
                    struct msg *h = r->stage[0].data;
                    if (q->opcode == OP_SENDMSG) // sent with the first part
                        h->control = h->space = 0;
                    uring_kick = true; // there may be more already
                    return -EAGAIN;
                }
            }
            return n == -EAGAIN || !r->progress ? n : (long)r->progress;
        }
        // An empty datagram is a message, an empty read from a stream its end.
        return r->selected && (n > 0 || (!n && !paired(r->file->socket))) ? message_out(r, n) : n;
    }
    bool send = q->opcode == OP_SEND, stream = r->file->socket->type == STREAM;
    uint64_t a[9] = {LENT, r->one.base + r->progress, r->one.len - r->progress, flags,
                     send ? q->off : 0, send ? (uint16_t)q->file_index : 0, [8] = send ? SYS_sendto : SYS_recvfrom};
    long n = unix_call(t, a);
    if (n < 0 && n != -EAGAIN)
        return r->progress ? (long)r->progress : n;
    if (n > 0)
        r->progress += n;
    // MSG_WAITALL goes on until the count, the end of the stream or an error.
    bool more = (q->op_flags & WAITALL) && stream && r->progress < r->one.len && !(q->op_flags & PEEK);
    if (n == -EAGAIN)
        return more || !r->progress ? -EAGAIN : (long)r->progress;
    if (n && more)
        uring_kick = true;
    return n && more ? -EAGAIN : (long)r->progress;
}

static long connect(struct request *r, struct task *t)
{
    t->deadline = r->begun; // the second attempt reports the outcome
    uint64_t a[9] = {LENT, r->sqe.addr, r->sqe.off, [8] = SYS_connect};
    long res = unix_call(t, a);
    return res == -EINPROGRESS ? -EAGAIN : res;
}

static long operate(struct request *r, struct task *t)
{
    struct sqe *q = &r->sqe;
    uint64_t fd = q->fd, a[9] = {0};
#define CALL(route, nr, ...) \
    do { uint64_t b[9] = {__VA_ARGS__}; memcpy(a, b, sizeof a); a[8] = nr; return route(t, a); } while (0)
    switch (q->opcode) {
    case OP_NOP: return 0;
    case OP_POLL_ADD: return poll_request(r);
    case OP_POLL_REMOVE: return poll_update(r);
    case OP_TIMEOUT: return timeout(r);
    case OP_TIMEOUT_REMOVE: return timeout_remove(r);
    case OP_CANCEL: return cancel(r);
    case OP_ACCEPT:
        if (!r->file->socket)
            return -ENOTSOCK;
        CALL(unix_call, SYS_accept4, LENT, q->addr, q->off, q->op_flags);
    case OP_CONNECT: return r->file->socket ? connect(r, t) : -ENOTSOCK;
    case OP_SHUTDOWN: CALL(unix_call, SYS_shutdown, LENT, q->len);
    case OP_SOCKET: CALL(unix_call, SYS_socket, fd, q->off, q->len);
    case OP_FSYNC:
        if (r->file->entry && (r->file->entry->node->ext || r->file->entry->node->device == VDA))
            return cache_sync(NULL); // parks, the stand-in cannot replay
        if (raw_disk(r->file))
            return -EOPNOTSUPP;
        CALL(files_call, q->op_flags & 1 ? SYS_fdatasync : SYS_fsync, LENT);
    case OP_SYNC_RANGE: // all of the volume instead of a part
        return !r->file->entry ? -ESPIPE : r->file->entry->node->ext ? cache_sync(NULL) : 0;
    case OP_FADVISE: CALL(files_call, SYS_fadvise64, LENT, q->off, q->len, q->op_flags);
    case OP_OPENAT:
        if (r->opening) {
            if (!pipe_paired(r->file))
                return PENDING;
            r->opening = false;
            return r->progress;
        }
        CALL(files_call, SYS_openat, fd, q->addr, q->op_flags, q->len);
    case OP_CLOSE: {
        if (q->file_index) {
            int none = q->fd ? -EINVAL : 0;
            struct ring *ring = r->ring;
            if (none || q->file_index > ring->nfiles)
                return -EINVAL;
            struct file **slot = &ring->files[q->file_index - 1], *old = *slot;
            *slot = NULL;
            if (!old)
                return -EBADF;
            uring_put(old);
            return 0;
        }
        struct file *f = getfile(t, q->fd);
        return !f || f->uring ? -EBADF : close_fd(t, q->fd);
    }
    case OP_PROVIDE: return uring_provide(r);
    case OP_REMOVE: return uring_remove(r);
    case OP_FILES_UPDATE:
        return (unsigned)q->off == ~0u ? uring_direct_all(r) : uring_files(t, r->ring, q->addr, q->off, q->len);
    case OP_STATX: CALL(metadata_call, SYS_statx, fd, q->addr, q->op_flags, q->len, q->off);
    case OP_FALLOCATE: CALL(metadata_call, SYS_fallocate, LENT, q->len, q->off, q->addr);
    case OP_MADVISE: CALL(advise_call, SYS_madvise, q->addr, q->len, q->op_flags);
    case OP_EPOLL_CTL: CALL(epoll_control, SYS_epoll_ctl, fd, q->len, q->off, q->addr);
    case OP_RENAMEAT: CALL(namespace_call, SYS_renameat2, fd, q->addr, (long)(int)q->len, q->off, q->op_flags);
    case OP_UNLINKAT: CALL(namespace_call, SYS_unlinkat, fd, q->addr, q->op_flags);
    case OP_MKDIRAT: CALL(namespace_call, SYS_mkdirat, fd, q->addr, q->len);
    case OP_SYMLINKAT: CALL(namespace_call, SYS_symlinkat, q->addr, fd, q->off);
    case OP_LINKAT: CALL(namespace_call, SYS_linkat, fd, q->addr, (long)(int)q->len, q->off, q->op_flags);
    }
    return uring_transfers(q->opcode) ? transfer(r, t) : message(r, t);
}

// A FIFO opened without its peer. The descriptor exists, the request waits.
static long opening(struct request *r, struct task *t, int fd)
{
    r->file = getfile(t, fd);
    r->file->refs++;
    r->progress = fd;
    r->opening = true;
    return PENDING;
}

// One attempt as a system call of the owner.
static long attempt(struct request *r)
{
    static struct task actor; // one attempt at a time, parked or not
    static struct frame frame;
    struct task *owner = r->owner;
    memcpy(&actor, owner, sizeof actor);
    frame.x[8] = SYS_io_uring_enter;
    actor.saved = &frame;
    actor.queue = NULL;
    actor.links = NULL;
    actor.wait_next = NULL;
    actor.wake = actor.deadline = actor.progress = 0;
    actor.state = RUNNING;
    actor.sleeping = NONE;
    actor.temporary = actor.bad_buffer = actor.bad_fd = false;
    actor.sigmask = BLOCKABLE; // only a kill cuts a transfer short
    actor.lent = r->file;
    actor.stage = r->stage;
    struct file *f = waits(r->file) ? r->file : NULL;
    unsigned nonblock = f ? f->flags & NONBLOCK : 0;
    if (f)
        f->flags |= NONBLOCK;
    this_cpu()->current->cold = 0;
    long res = operate(r, &actor);
    if (f)
        f->flags = (f->flags & ~NONBLOCK) | nonblock;
    if (f && f->ops) // a signalfd took signals, and such reads never park
        owner->pending = actor.pending;
    else
        owner->pending |= actor.pending; // SIGPIPE went to the owner's inbox
    if (actor.queue) {
        cancel_wait(&actor);
        res = r->sqe.opcode == OP_OPENAT ? opening(r, owner, res) : -EAGAIN;
    }
    r->begun = true;
    if (res == REPLAY)
        res = -EAGAIN;
    // Only terminals and devices take O_NONBLOCK literally, as on Linux.
    bool once = (uring_transfers(r->sqe.opcode) && !r->multi &&
                 ((nonblock && r->file->entry && !r->file->pipe) || (r->sqe.op_flags & 8))) ||
                (sends(r->sqe.opcode) && (r->sqe.op_flags & DONTWAIT));
    return res == -EAGAIN && f && !once ? PENDING : res;
}

// A call that failed only for lack of a page has undone its work. Bring the
// page in and try again. That can fail for a while when memory is short, then
// the request waits for the worker. Returns PENDING or the result.
#define SOON 1000000UL
#define PATIENCE 10000000000UL
static long insist(struct request *r)
{
    struct task *self = this_cpu()->current;
    bool file = uring_transfers(r->sqe.opcode) && regular(r->file);
    r->retry = 0;
    for (unsigned tries = 0; tries < 8; tries++) {
        uring_load(r);
        long res = attempt(r);
        if (res > 0 && file && res + r->moved < r->expect && self->cold) {
            advance(r->stage[0].data, res);
            r->moved += res;
            if (r->sqe.off != -1UL)
                r->sqe.off += res;
            tries = 0;
        } else if (res >= 0 || res == PENDING || !self->cold)
            return r->moved && res != PENDING ? (long)r->moved + (res > 0 ? res : 0) : res;
        if (fault_park(r->owner, self->cold, 1, self->coldneed) == -EFAULT)
            return r->moved ? (long)r->moved : -EFAULT;
    }
    uint64_t now = uring_now();
    if (!r->hungry)
        r->hungry = now;
    if (now - r->hungry > PATIENCE)
        return r->moved ? (long)r->moved : -ENOMEM;
    r->retry = now + SOON;
    return PENDING;
}

long uring_issue(struct request *r)
{
    unsigned op = r->sqe.opcode;
    r->cflags = 0;
    if (uring_takes_file(op) && !r->file) { // now, so a chain may open it first
        r->file = find(r, r->sqe.flags & FIXED_FILE);
        if (!r->file)
            return -EBADF;
        if (r->file->uring && op != OP_POLL_ADD)
            return -EINVAL;
        if (op == OP_READ_MULTI && !r->file->edges) // nothing to wait for
            return -EBADFD;
        // Honour RECVSEND_POLL_FIRST by waiting for an event.
        if (sends(op) && (r->sqe.ioprio & 1) &&
            !(poll_file(r->owner, r->file) & (op == OP_SEND || op == OP_SENDMSG ? 0x1c : 0x19)))
            return PENDING;
    }
    // Buffers may run out while nothing is there to receive. Only TCP knows that
    // right after a completion, other sockets ask for the next buffer at once.
    struct local *from = r->again && r->file ? r->file->socket : NULL;
    bool eager = from && !(from->inet && from->type == STREAM);
    r->again = false;
    if (r->selected && r->begun && !r->retry && !eager && op != OP_SEND && waits(r->file) &&
        !(poll_file(r->owner, r->file) & (POLL_IN | POLL_ERR | POLL_HUP)))
        return PENDING;
    bool polled = (r->ring->flags & SETUP_IOPOLL) && uring_transfers(op);
    if (polled && (!(r->file->flags & DIRECT) || !regular(r->file) ||
                   !(r->file->entry->node->ext || r->file->entry->node->device == VDA)))
        return -EOPNOTSUPP;
    struct image *mm = uring_adopt(r->owner);
    disk_poller = polled ? this_cpu()->current : NULL;
    long res = 0;
    if (r->selected && !r->progress && !r->moved) {
        res = uring_pick(r, r->want);
        if (!res && op == OP_RECVMSG)
            res = message_in(r);
    }
    if (!res)
        res = insist(r);
    // A read at the end of a file keeps its buffer, unlike a receive.
    if (r->selected && (res > 0 || (!res && uring_transfers(op))))
        uring_spend(r, res);
    if (res >= 0 && r->sqe.file_index && (op == OP_OPENAT || op == OP_ACCEPT || op == OP_SOCKET))
        res = uring_direct(r, res);
    struct local *s = res >= 0 && r->file ? r->file->socket : NULL;
    if (s && (op == OP_ACCEPT ? s->first != NULL : (op == OP_RECV || op == OP_RECVMSG) && s->head))
        r->cflags |= CQE_NONEMPTY;
    disk_poller = NULL;
    uring_disown(mm);
    return res;
}
