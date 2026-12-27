// io_uring ABI and kernel objects. uring.c owns setup, mapping, registration
// and waiting, uring_run.c the request life cycle, uring_op.c each operation,
// uring_prep.c its arguments, uring_reg.c registration, uring_buf.c provided
// buffers and uring_sq.c the submission polling of SQPOLL rings.
#pragma once
#include <kernel/unix.h>
#include <kernel/poll.h>

struct sqe {
    uint8_t opcode, flags;
    uint16_t ioprio;
    int fd;
    uint64_t off, addr;
    uint32_t len, op_flags;
    uint64_t user_data;
    uint16_t buf_index, personality;
    uint32_t file_index;
    uint64_t addr3, pad;
};
struct cqe { uint64_t user_data; int res; unsigned flags; };
_Static_assert(sizeof(struct sqe) == 64 && sizeof(struct cqe) == 16, "io_uring ABI");

enum { FIXED_FILE = 1, DRAIN = 2, LINKED = 4, HARDLINK = 8, ASYNC = 16, BUFFER_SELECT = 32, SKIP_CQE = 64 };

enum {
    OP_NOP,
    OP_READV,
    OP_WRITEV,
    OP_FSYNC,
    OP_READ_FIXED,
    OP_WRITE_FIXED,
    OP_POLL_ADD,
    OP_POLL_REMOVE,
    OP_SYNC_RANGE = 8,
    OP_SENDMSG,
    OP_RECVMSG,
    OP_TIMEOUT,
    OP_TIMEOUT_REMOVE,
    OP_ACCEPT,
    OP_CANCEL,
    OP_LINK_TIMEOUT,
    OP_CONNECT,
    OP_FALLOCATE,
    OP_OPENAT,
    OP_CLOSE,
    OP_FILES_UPDATE,
    OP_STATX,
    OP_READ,
    OP_WRITE,
    OP_FADVISE,
    OP_MADVISE,
    OP_SEND,
    OP_RECV,
    OP_EPOLL_CTL = 29,
    OP_PROVIDE = 31,
    OP_REMOVE,
    OP_SHUTDOWN = 34,
    OP_RENAMEAT,
    OP_UNLINKAT,
    OP_MKDIRAT,
    OP_SYMLINKAT,
    OP_LINKAT,
    OP_SOCKET = 45,
    OP_READ_MULTI = 49,
    OP_LAST
};
enum { CQE_BUFFER = 1, CQE_MORE = 2, CQE_NONEMPTY = 4, CQE_BUF_MORE = 16 }; // the buffer ID is in the upper half
#define STAGED (1UL << 62) // address of the single vector, never a user one
#define HEADER (STAGED + 4096) // and of the message header of a multishot recvmsg
#define PENDING INT64_MIN // not finished, try again after an event
#define SETUP_IOPOLL 1u
#define SETUP_SQPOLL 2u
#define SETUP_DISABLED (1u << 6)
#define SETUP_SUBMIT_ALL (1u << 7)
#define SETUP_SINGLE (1u << 12)
#define SETUP_DEFER (1u << 13)
#define SETUP_NO_ARRAY (1u << 16)

struct links { struct request *next, *prev; };
enum membership { QUEUED, NAMED, SLEEPING, MEMBERSHIPS }; // in a queue, a bucket and at a file
struct request {
    struct links on[MEMBERSHIPS];
    struct requests *queue; // active, parked or deferred, or NULL
    struct request *link, *timer; // rest of the chain, armed LINK_TIMEOUT
    struct ring *ring;
    struct task *owner;
    struct file *file;
    struct sqe sqe;
    uint64_t deadline, expect, pass;
    uint64_t retry, hungry; // next attempt and first one that failed for lack of memory
    uint64_t interval, moved; // of a multishot timeout, bytes of a transfer that goes on
    unsigned target, progress;
    unsigned cflags, seen; // flags of the next completion, edges a multishot poll reported
    size_t want; // limit for a provided buffer
    struct msg asked; // header of a recvmsg into provided buffers
    int error; // found while preparing
    uint16_t bid;
    bool begun, running, counted, drain, opening;
    bool multi, selected; // goes on after a completion, uses a provided buffer
    bool again; // the attempt right after a completion
    struct vector one;
    struct stage stage[4];
};
struct overflow { struct overflow *next; struct cqe cqe; };
// Adjacent provided buffers, handed over by one request.
struct run { struct run *next; uint64_t addr; unsigned len, bid, count; };
// A buffer group: runs, or a ring in kernel (mem) or user memory.
struct group {
    struct group *next;
    unsigned id, mask, nruns;
    uint16_t head;
    bool ring, partial;
    struct run *runs, **end;
    struct dentry *mem;
    uintptr_t user;
};
struct ring {
    struct ring *next;
    struct file *file;
    struct dentry *rings, *sqes;
    unsigned flags, sq_entries, cq_entries, array;
    unsigned sq_head, cq_tail; // trusted copies of what the kernel publishes
    unsigned seq, counted, timeouts, started, dropped, lost;
    bool draining, rescan, event_async;
    uint64_t pass, visit, swept;
    uint64_t unfinished; // pass of the worker that ran out of time
    struct request *cursor; // next one of the innermost scan
    uint64_t scanner;
    struct requests active, parked, deferred; // retried on every pass, waiting for a file, behind a drain
    struct requests *table; // active and parked ones by user data
    unsigned table_mask;
    struct overflow *spill, **spill_end;
    unsigned spilled;
    struct file **files, *eventfd;
    struct vector *buffers;
    unsigned nfiles, nbuffers;
    unsigned slot_from, slot_to; // where free slots are chosen
    struct process *buffer_owner;
    struct group *groups;
    bool shared; // a buffer ring lies in memory of buffer_owner
    struct task *submitter;
    struct task *sq_owner; // on whose behalf an SQPOLL ring runs
    bool polling, sq_dead;
    uint64_t idle, until; // how long to poll without work, and when that ends
    struct wait_queue wait;
    struct edges edges;
};

extern struct ring *uring_rings;
extern bool uring_kick;
extern unsigned uring_armed; // units waiting on any ring
extern unsigned uring_loose; // those among them that any event might finish
extern struct task uring_worker;
extern struct process uring_idle; // what the worker belongs to between requests

// uring.c
long uring_setup(struct task *, uint64_t *);
long uring_register(struct task *, uint64_t *);
long uring_enter(struct task *, uint64_t *);
void uring_leave(struct task *); // the call is over
struct dentry *uring_memory(size_t size); // pages for a mapped ring, never punched
struct dentry *uring_map(struct file *, uint64_t *offset);
int uring_events(struct file *);
void uring_close(struct file *);
// Parks for cold pages, -EFAULT means a bad address and -ENOMEM no memory for long.
int uring_import(struct task *, void *, uintptr_t, size_t);
void uring_put(struct file *);
unsigned *uring_word(struct ring *, unsigned at);
// Offsets of the shared words in the ring page.
enum { SQ_HEAD = 0, SQ_TAIL = 64, CQ_HEAD = 128, CQ_TAIL = 192, SQ_MASK = 256, CQ_MASK = 260,
       SQ_ENTRIES = 264, CQ_ENTRIES = 268, SQ_DROPPED = 272, SQ_FLAGS = 276, CQ_FLAGS = 280,
       CQ_OVERFLOW = 284, CQES = 320 };

// uring_reg.c
long uring_files(struct task *, struct ring *, uintptr_t, unsigned off, unsigned n);
long uring_direct(struct request *, int fd); // move a new descriptor to file_index
long uring_direct_all(struct request *);
void uring_drop_files(struct ring *);
void uring_drop_buffers(struct ring *);

// uring_buf.c. pick finds a buffer, spend takes it once it holds something.
int uring_pick(struct request *, size_t want);
void uring_spend(struct request *, size_t used);
long uring_provide(struct request *);
long uring_remove(struct request *);
long uring_groups(struct task *, struct ring *, unsigned op, uintptr_t, unsigned n);
struct dentry *uring_group_map(struct ring *, uint64_t offset);
void uring_drop_groups(struct ring *);

// uring_run.c
long uring_submit(struct ring *, struct task *, unsigned count, bool *yield);
void uring_scan(struct ring *, struct process *only);
void uring_flush(struct ring *);
void uring_inherit(struct task *); // a thread ends, its process goes on
void uring_exit(struct task *);
void uring_drop(struct ring *);
bool uring_due(void);
uint64_t uring_next(void);
struct frame *uring_schedule(void);
bool uring_supported(unsigned op);
long uring_cancel(struct ring *, struct request *self, bool (*match)(struct request *, struct request *), bool named,
                  bool all);
uint64_t uring_now(void);
bool uring_in_worker(void);

void uring_flags(struct ring *); // publish the SQ flags
void uring_exec(struct task *);
struct image *uring_adopt(struct task *); // let the worker act for its process
void uring_disown(struct image *);

// uring_wait.c
void uring_append(struct requests *, struct request *);
void uring_unlink(struct request *);
void uring_park(struct request *);
void uring_retry(struct request *);
void uring_wake(struct edges *);
void uring_rename(struct request *, uint64_t user_data);
struct requests *uring_bucket(struct ring *, uint64_t user_data);
struct request *uring_find(struct ring *, struct request *self, bool (*match)(struct request *, struct request *));

// uring_sq.c
bool uring_sq_due(void);
bool uring_watching(void); // for idle CPUs, without the lock
bool uring_noticed(void);
void uring_sq_wake(struct ring *);
void uring_sq_run(struct ring *);
void uring_sq_stop(struct ring *);

// uring_prep.c
int uring_prepare(struct request *);

// uring_op.c
bool uring_takes_file(unsigned op);
bool uring_transfers(unsigned op);
bool uring_goes_on(struct request *, long result); // after this completion
long uring_issue(struct request *);
void uring_load(struct request *); // uring_load.c
bool uring_failed(struct request *, long result);
