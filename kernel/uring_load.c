// Loads the user memory of an io_uring request before an attempt. uring_load
// may park for the disk in the submitter or in the worker.
#include <kernel/disk.h>
#include <kernel/signal.h>
#include <kernel/smp.h>
#include <kernel/uring.h>

static void load_vectors(struct request *r, unsigned i, size_t count, unsigned need)
{
    const struct vector *v = r->stage[i].data;
    for (size_t j = 0; v && j < count; j++)
        fault_park(r->owner, v[j].base, v[j].len, need);
}

static void load(struct request *r)
{
    struct sqe *q = &r->sqe;
    struct task *t = r->owner;
    const struct msg *h = r->stage[0].data;
    switch (q->opcode) {
    case OP_READ: case OP_READ_FIXED: case OP_READ_MULTI: case OP_RECV:
        fault_park(t, r->one.base, r->one.len, 2);
        break;
    case OP_WRITE: case OP_WRITE_FIXED: case OP_SEND: fault_park(t, r->one.base, r->one.len, 1); break;
    case OP_READV: load_vectors(r, 0, r->selected ? 1 : q->len, 2); break;
    case OP_WRITEV: load_vectors(r, 0, q->len, 1); break;
    case OP_SENDMSG: load_vectors(r, 1, h ? h->count : 0, 1); break;
    case OP_RECVMSG:
        load_vectors(r, 1, h ? h->count : 0, 2);
        if (h) {
            if (!r->multi)
                fault_park(t, q->addr, sizeof *h, 2);
            fault_park(t, h->name, h->namelen < 128 ? h->namelen : 128, 2);
            fault_park(t, h->control, h->space, 2);
        }
        break;
    case OP_ACCEPT:
        fault_park(t, q->addr, 128, 2);
        fault_park(t, q->off, 4, 2);
        break;
    case OP_STATX: fault_park(t, q->off, 256, 2); // fall through
    case OP_OPENAT: case OP_UNLINKAT: case OP_MKDIRAT: fault_park(t, q->addr, PATHLEN, 1); break;
    case OP_RENAMEAT: case OP_SYMLINKAT: case OP_LINKAT:
        fault_park(t, q->addr, PATHLEN, 1);
        fault_park(t, q->off, PATHLEN, 1);
        break;
    case OP_EPOLL_CTL: fault_park(t, q->addr, EPOLL_EVENT, 1); break;
    case OP_MADVISE: // POPULATE_READ and POPULATE_WRITE
        if (q->op_flags == 22 || q->op_flags == 23)
            fault_park(t, q->addr, q->len, q->op_flags - 21);
        break;
    default: break;
    }
}

// An attempt cannot start over halfway, so load the pages it will touch until
// none is missing. A bad address shows up again during the operation itself.
void uring_load(struct request *r)
{
    unsigned seen;
    int tries = 8;
    do {
        seen = fault_parks;
        load(r);
    } while (seen != fault_parks && --tries);
}
