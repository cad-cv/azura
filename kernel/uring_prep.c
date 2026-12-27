// uring_prepare validates a request and copies whatever its later attempts
// read again. EL0 may change that memory once the submission is over.
#include <kernel/disk.h>
#include <kernel/signal.h>
#include <kernel/uring.h>

// Keep a copy of user memory that later attempts will read again.
static int keep(struct request *r, unsigned i, uintptr_t at, size_t len)
{
    if (!at || !len)
        return 0;
    void *data = kmalloc(len);
    if (!data)
        return -ENOMEM;
    r->stage[i] = (struct stage){at, len, data};
    return uring_import(r->owner, data, at, len);
}

static int keep_vectors(struct request *r, unsigned i, uintptr_t at, size_t n)
{
    if (n > 1024)
        return -EINVAL;
    int err = keep(r, i, at, n * sizeof(struct vector));
    if (err || !n)
        return err;
    if (!at)
        return -EFAULT;
    const struct vector *v = r->stage[i].data;
    for (size_t j = 0; j < n; j++) {
        if (v[j].len > INT64_MAX - r->expect)
            return -EINVAL;
        r->expect += v[j].len;
    }
    return 0;
}

static int keep_message(struct request *r)
{
    int err = keep(r, 0, r->sqe.addr, sizeof(struct msg));
    if (err || !r->stage[0].data)
        return err ? err : -EFAULT;
    const struct msg *h = r->stage[0].data;
    if (h->count > 1024)
        return -EMSGSIZE;
    err = keep_vectors(r, 1, h->iov, h->count);
    if (err || r->sqe.opcode == OP_RECVMSG)
        return err;
    if (h->space > 20480) // optmem_max
        return -ENOBUFS;
    err = keep(r, 2, h->name, h->namelen > 128 ? 0 : h->namelen);
    return err ? err : keep(r, 3, h->control, h->control ? h->space : 0);
}

// The buffers come later. Keep what was asked for, the header is scratch.
static int select_message(struct request *r)
{
    r->asked = *(struct msg *)r->stage[0].data;
    if (r->asked.count > 1)
        return -EINVAL;
    r->want = r->expect;
    if (r->stage[1].data)
        kfree(r->stage[1].data);
    r->stage[0].at = HEADER;
    r->stage[1] = (struct stage){STAGED, sizeof r->one, &r->one};
    return 0;
}

// POLL_FIRST 1 and MULTISHOT 2, which needs buffers of its own.
static int receives(struct request *r)
{
    struct sqe *q = &r->sqe;
    bool in = q->opcode == OP_RECV || q->opcode == OP_RECVMSG;
    r->multi = q->ioprio & 2;
    return q->ioprio & (in ? ~3u : ~1u) || (r->multi && (!r->selected || (q->op_flags & WAITALL))) ? -EINVAL : 0;
}

static int read_time(struct request *r, uintptr_t at, unsigned flags, uint64_t *deadline)
{
    long ts[2];
    int err = uring_import(r->owner, ts, at, sizeof ts);
    if (err)
        return err;
    if (ts[0] < 0 || (unsigned long)ts[1] >= 1000000000)
        return -EINVAL;
    uint64_t limit = INT64_MAX / 2; // leaves room to add the current time
    *deadline = (uint64_t)ts[0] > limit / 1000000000 ? limit : ts[0] * 1000000000UL + ts[1];
    if ((flags & 9) == 9) { // absolute CLOCK_REALTIME
        uint64_t offset = realtime_offset();
        *deadline = *deadline > offset ? *deadline - offset : 0;
    }
    *deadline += !*deadline;
    return 0;
}

// Classes realtime, best effort and idle. Requests are not ordered by it.
static bool priority(unsigned ioprio)
{
    return ioprio >> 13 && ioprio >> 13 <= 3 && (ioprio & 0x1fff) < 8;
}

static bool receives_flags(unsigned op)
{
    return op == OP_ACCEPT || op == OP_SEND || op == OP_RECV || op == OP_SENDMSG || op == OP_RECVMSG;
}

static bool selects(unsigned op)
{
    return op == OP_READ || op == OP_READV || op == OP_RECV || op == OP_RECVMSG || op == OP_SEND || op == OP_READ_MULTI;
}

// Counts and identifiers of OP_PROVIDE and OP_REMOVE.
static int provided(struct sqe *q)
{
    unsigned n = q->fd;
    bool add = q->opcode == OP_PROVIDE;
    if (q->op_flags || q->file_index || (!add && (q->addr || q->len || q->off)))
        return -EINVAL;
    if (!n || n > 65536)
        return add ? -E2BIG : -EINVAL;
    if (!add)
        return 0;
    if (q->addr >= USER_TOP || (uint64_t)q->len * n > USER_TOP - q->addr)
        return -EFAULT;
    if (q->off > 65535)
        return -E2BIG;
    if (q->off + n > 65536)
        return -EINVAL;
    if (q->len > 0x7ffff000)
        q->len = 0x7ffff000;
    return 0;
}

int uring_prepare(struct request *r)
{
    struct sqe *q = &r->sqe;
    int err;
    if (!uring_supported(q->opcode) || (q->flags & 128) || q->personality)
        return -EINVAL;
    if ((r->ring->flags & SETUP_IOPOLL) && !(uring_transfers(q->opcode) || q->opcode == OP_NOP ||
        q->opcode == OP_PROVIDE || q->opcode == OP_REMOVE || q->opcode == OP_FILES_UPDATE))
        return -EINVAL;
    r->selected = q->flags & BUFFER_SELECT;
    if (r->selected && !selects(q->opcode))
        return -EOPNOTSUPP;
    if (q->ioprio && !receives_flags(q->opcode) && !(uring_transfers(q->opcode) && priority(q->ioprio)))
        return -EINVAL;
    if ((q->flags & SKIP_CQE) && (q->flags & DRAIN))
        return -EOPNOTSUPP;
    if ((q->flags & FIXED_FILE) && !uring_takes_file(q->opcode))
        return q->opcode == OP_CLOSE ? -EBADF : -EINVAL;
    r->expect = r->want = q->len;
    switch (q->opcode) {
    case OP_NOP: return q->op_flags ? -EINVAL : 0;
    case OP_READ: case OP_WRITE: case OP_READ_FIXED: case OP_WRITE_FIXED:
        r->one = (struct vector){q->addr, q->len};
        r->stage[0] = (struct stage){STAGED, sizeof r->one, &r->one};
        return 0;
    case OP_READV: case OP_WRITEV:
        r->expect = 0;
        if (r->selected && q->len != 1)
            return -EINVAL;
        err = keep_vectors(r, 0, q->addr, q->len);
        if (!err && r->selected) { // from here on like OP_READ
            r->want = r->expect;
            kfree(r->stage[0].data);
            r->stage[0] = (struct stage){STAGED, sizeof r->one, &r->one};
        }
        return err;
    case OP_SENDMSG: case OP_RECVMSG:
        r->expect = 0;
        err = receives(r);
        if (err || (err = keep_message(r)))
            return err;
        return r->selected ? select_message(r) : 0;
    case OP_SEND:
        r->one = (struct vector){q->addr, q->len};
        return q->ioprio & ~1u ? -EINVAL
                               : keep(r, 0, q->off, (uint16_t)q->file_index > 128 ? 0 : (uint16_t)q->file_index);
    case OP_RECV:
        r->one = (struct vector){q->addr, q->len};
        return r->want && (q->ioprio & 2) ? -EINVAL : receives(r);
    case OP_ACCEPT:
        r->multi = q->ioprio & 1;
        return q->ioprio & ~1u || q->len || (r->multi && q->file_index && ~q->file_index) ||
               (q->file_index && (q->op_flags & CLOEXEC)) ? -EINVAL : 0;
    case OP_READ_MULTI: // buffers, length and address come from the group
        r->multi = true;
        r->stage[0] = (struct stage){STAGED, sizeof r->one, &r->one};
        return !r->selected || q->addr || q->len ? -EINVAL : 0;
    case OP_RENAMEAT: case OP_LINKAT: case OP_SYMLINKAT: { // a bad address comes before a missing file
        char c;
        err = uring_import(r->owner, &c, q->addr, 1);
        return err ? err : uring_import(r->owner, &c, q->off, 1);
    }
    case OP_CONNECT: return keep(r, 0, q->addr, q->off > 128 ? 0 : q->off);
    case OP_OPENAT: return q->file_index && (q->op_flags & CLOEXEC) ? -EINVAL : 0;
    case OP_SOCKET: return q->op_flags || (q->file_index && (q->off & CLOEXEC)) ? -EINVAL : 0;
    case OP_SYNC_RANGE: return q->op_flags & ~7u ? -EINVAL : 0;
    case OP_FSYNC: return q->op_flags & ~1u ? -EINVAL : 0;
    case OP_POLL_ADD: // ADD_MULTI 1, ADD_LEVEL 8
        r->multi = q->len & 1;
        return q->len & ~9u || q->off || q->addr ? -EINVAL : 0;
    case OP_POLL_REMOVE: // UPDATE_EVENTS 2, UPDATE_USER_DATA 4
        return q->len & ~7u || q->len == 1 || (q->off && !(q->len & 4)) || (q->op_flags && !(q->len & 2)) ? -EINVAL : 0;
    case OP_TIMEOUT: case OP_LINK_TIMEOUT: {
        unsigned known = q->opcode == OP_TIMEOUT ? 45 + 64 : 13;
        r->multi = q->op_flags & known & 64;
        if (q->len != 1 || (q->op_flags & ~known) || (q->op_flags & 12) == 12 ||
            (q->op_flags & 65) == 65 || (q->off && q->opcode == OP_LINK_TIMEOUT))
            return -EINVAL;
        err = read_time(r, q->addr, q->op_flags, &r->deadline);
        r->interval = r->deadline;
        return err;
    }
    case OP_TIMEOUT_REMOVE: {
        unsigned f = q->op_flags;
        if (q->len || (f && (!(f & 18) || (f & ~31u) || (f & 12) == 12)))
            return -EINVAL;
        return f ? read_time(r, q->off, f, &r->deadline) : 0;
    }
    case OP_CANCEL: return q->op_flags & ~63u || q->off ? -EINVAL : 0;
    case OP_PROVIDE: case OP_REMOVE: return provided(q);
    default: return 0;
    }
}
