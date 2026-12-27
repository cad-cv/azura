// System V message queues: msgget, msgsnd, msgrcv and msgctl. Messages live
// in the kernel heap, a full queue holds MSGMNB bytes of text.
#include <kernel/sysno.h>
#include <kernel/ipc.h>

#define MSGMAX 8192
#define MSGMNB 16384
#define MSG_NOERROR 010000
#define MSG_EXCEPT 020000
#define MSG_COPY 040000
struct note {
    struct note *next;
    long type;
    size_t len;
    char text[];
};
struct queue {
    struct ipc ipc;
    struct note *first;
    unsigned long bytes, count, limit;
    long sent, received, changed;
    unsigned sender, receiver;
    struct wait_queue readers, writers;
};
static struct ipc_table *queues; // of the caller's namespace, set by every call

void msg_free(struct ipc *ipc)
{
    struct queue *q = (struct queue *)ipc;
    wake_all(&q->readers);
    wake_all(&q->writers);
    ipc_remove(ipc);
    while (q->first) {
        struct note *m = q->first;
        q->first = m->next;
        kfree(m);
    }
    kfree(q);
}

static long make(struct task *t, struct ipc **out, uint64_t size)
{
    (void)t;
    (void)size;
    struct queue *q = kmalloc(sizeof *q);
    if (!q)
        return -ENOMEM;
    *q = (struct queue){.limit = MSGMNB, .changed = ipc_now()};
    *out = &q->ipc;
    return 0;
}

static uint64_t size_of(struct ipc *p)
{
    (void)p;
    return 0;
}

// The queue, or the error for one that is gone, maybe since the call slept.
static long gone(struct task *t)
{
    long err = t->progress ? -EIDRM : -EINVAL;
    t->progress = 0;
    return err;
}

static long send(struct task *t, uint64_t *a)
{
    struct space *mm = &t->proc->mm->space;
    long type;
    size_t len = a[2];
    if ((int)a[0] < 0 || len > MSGMAX)
        return -EINVAL;
    if (copy_from_user(mm, &type, a[1], sizeof type))
        return -EFAULT;
    if (type < 1)
        return -EINVAL;
    struct queue *q = (struct queue *)ipc_find(queues, a[0]);
    if (!q)
        return gone(t);
    if (!ipc_access(t, &q->ipc, 2))
        return -EACCES;
    if (q->bytes + len > q->limit || q->count >= q->limit) {
        if (a[3] & IPC_NOWAIT)
            return -EAGAIN;
        t->progress = 1;
        return ipc_sleep(t, &q->writers, NULL);
    }
    struct note *m = kmalloc(sizeof *m + len);
    if (!m)
        return -ENOMEM;
    m->next = NULL;
    m->type = type;
    m->len = len;
    if (copy_from_user(mm, m->text, a[1] + sizeof type, len)) {
        kfree(m);
        return -EFAULT;
    }
    struct note **p = &q->first;
    while (*p)
        p = &(*p)->next;
    *p = m;
    q->bytes += len;
    q->count++;
    q->sent = ipc_now();
    q->sender = t->proc->pid;
    t->progress = 0;
    wake_all(&q->readers);
    return 0;
}

// type 0 takes the oldest, positive an equal type (or any other with
// MSG_EXCEPT), negative the lowest type up to its absolute value.
static struct note **select(struct queue *q, long type, unsigned flags)
{
    struct note **best = NULL;
    long index = 0, limit = type == INT64_MIN ? INT64_MAX : -type;
    for (struct note **p = &q->first; *p; p = &(*p)->next, index++) {
        long have = (*p)->type;
        if (flags & MSG_COPY) { // type names a position
            if (index == type)
                return p;
        } else if (!type || (type > 0 && (have == type) == !(flags & MSG_EXCEPT)))
            return p;
        else if (type < 0 && have <= limit && (!best || have < (*best)->type))
            best = p;
    }
    return best;
}

static long receive(struct task *t, uint64_t *a)
{
    struct space *mm = &t->proc->mm->space;
    size_t len = a[2];
    unsigned flags = a[4];
    bool copy = flags & MSG_COPY;
    if ((int)a[0] < 0 || (long)len < 0 || (copy && (!(flags & IPC_NOWAIT) || (flags & MSG_EXCEPT))))
        return -EINVAL;
    struct queue *q = (struct queue *)ipc_find(queues, a[0]);
    if (!q)
        return gone(t);
    if (!ipc_access(t, &q->ipc, 4))
        return -EACCES;
    struct note **p = select(q, a[3], flags);
    if (!p) {
        if (flags & IPC_NOWAIT)
            return -ENOMSG;
        t->progress = 1;
        return ipc_sleep(t, &q->readers, NULL);
    }
    t->progress = 0;
    struct note *m = *p;
    if (m->len > len && !(flags & MSG_NOERROR))
        return -E2BIG;
    if (len > m->len)
        len = m->len;
    // Linux drops the message on a bad address, keeping it loses nothing.
    if (copy_to_user(mm, a[1], &m->type, sizeof m->type) || copy_to_user(mm, a[1] + sizeof m->type, m->text, len))
        return -EFAULT;
    if (copy)
        return len;
    *p = m->next;
    q->bytes -= m->len;
    q->count--;
    q->received = ipc_now();
    q->receiver = t->proc->pid;
    kfree(m);
    wake_all(&q->writers);
    return len;
}

struct msg_state { // struct msqid64_ds
    struct ipc_perm perm;
    long sent, received, changed;
    unsigned long bytes, count, limit;
    int sender, receiver;
    unsigned long unused[2];
};

static long control(struct task *t, uint64_t *a)
{
    struct space *mm = &t->proc->mm->space;
    int cmd = a[1];
    if (cmd == IPC_INFO || cmd == 12) { // MSG_INFO
        struct { int pool, map, max, mnb, mni, ssz, tql; unsigned short seg; } info = {
            IPC_SLOTS * MSGMNB / 1024, MSGMNB, MSGMAX, MSGMNB, IPC_SLOTS, 16, MSGMNB, 0xffff};
        if (cmd == 12) {
            info.pool = info.map = info.tql = 0;
            for (unsigned i = 0; i < IPC_SLOTS; i++) {
                struct queue *q = (struct queue *)queues->slot[i];
                if (q) {
                    info.pool++;
                    info.map += q->count;
                    info.tql += q->bytes;
                }
            }
        }
        return copy_to_user(mm, a[2], &info, sizeof info) ? -EFAULT : ipc_highest(queues);
    }
    bool index = cmd == 11 || cmd == 13; // MSG_STAT and MSG_STAT_ANY
    struct queue *q = index ? (struct queue *)(a[0] < IPC_SLOTS ? queues->slot[a[0]] : NULL)
                            : (struct queue *)ipc_find(queues, a[0]);
    if (!q)
        return -EINVAL;
    if (cmd == IPC_STAT || index) {
        if (cmd != 13 && !ipc_access(t, &q->ipc, 4))
            return -EACCES;
        struct msg_state out = {ipc_shown(t, &q->ipc), q->sent, q->received, q->changed, q->bytes, q->count, q->limit,
                                pid_out(t, q->sender), pid_out(t, q->receiver), {0}};
        return copy_to_user(mm, a[2], &out, sizeof out) ? -EFAULT : index ? q->ipc.id : 0;
    }
    if (cmd != IPC_RMID && cmd != IPC_SET)
        return -EINVAL;
    struct msg_state in;
    if (cmd == IPC_SET && copy_from_user(mm, &in, a[2], sizeof in))
        return -EFAULT;
    if (!ipc_owner(t, &q->ipc) || (cmd == IPC_SET && in.limit > MSGMNB && !capable(t, CAP_SYS_RESOURCE)))
        return -EPERM;
    if (cmd == IPC_SET) {
        wake_all(&q->readers);
        wake_all(&q->writers);
        int err = ipc_update(t, &q->ipc, &in.perm);
        if (err)
            return err;
        q->limit = in.limit;
        q->changed = ipc_now();
        return 0;
    }
    msg_free(&q->ipc);
    return 0;
}

long msg_call(struct task *t, uint64_t *a)
{
    queues = ipc_tables(t, IPC_MSG);
    switch (a[8]) {
    case SYS_msgget: return ipc_get(t, queues, a[0], a[1], 0, make, size_of);
    case SYS_msgctl: return control(t, a);
    case SYS_msgrcv: return receive(t, a);
    default: return send(t, a);
    }
}

void msg_proc(struct task *t)
{
    queues = ipc_tables(t, IPC_MSG);
    emit("       key      msqid perms      cbytes       qnum lspid lrpid   uid   gid  cuid  cgid      stime"
         "      rtime      ctime\n");
    for (unsigned i = 0; i < IPC_SLOTS; i++) {
        struct queue *q = (struct queue *)queues->slot[i];
        if (q)
            emit("%u %u %o %l %l %u %u %u %u %u %u %l %l %l\n", (unsigned)q->ipc.perm.key, (unsigned)q->ipc.id,
                 (uint64_t)q->ipc.perm.mode, q->bytes, q->count, pid_out(t, q->sender), pid_out(t, q->receiver),
                 uid_out(t, q->ipc.perm.uid), gid_out(t, q->ipc.perm.gid), uid_out(t, q->ipc.perm.cuid),
                 gid_out(t, q->ipc.perm.cgid), (uint64_t)q->sent, (uint64_t)q->received, (uint64_t)q->changed);
    }
}
