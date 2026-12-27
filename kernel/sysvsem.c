// System V semaphores: semget, semop, semtimedop and semctl. Operations apply
// all at once or not at all.
#include <kernel/sysno.h>
#include <kernel/ipc.h>

#define SEMMSL 250
#define SEMOPM 500
#define SEMVMX 32767
#define SEM_UNDO 0x1000
struct cell { unsigned short value; unsigned pid; };
struct set {
    struct ipc ipc;
    unsigned count;
    long operated, changed;
    struct wait_queue waiters;
    struct cell cells[];
};
struct undo {
    struct undo *next;
    unsigned pid;
    struct set *set;
    int adjust[];
};
struct operation { unsigned short num; short op, flags; };
static struct ipc_table *sets; // of the caller's namespace, set by every call
static struct undo *undos;

static long make(struct task *t, struct ipc **out, uint64_t count)
{
    (void)t;
    if (!count || count > SEMMSL)
        return -EINVAL;
    size_t size = sizeof(struct set) + count * sizeof(struct cell);
    struct set *s = kmalloc(size);
    if (!s)
        return -ENOMEM;
    memset(s, 0, size);
    s->count = count;
    s->changed = ipc_now();
    *out = &s->ipc;
    return 0;
}

static uint64_t size_of(struct ipc *p)
{
    return ((struct set *)p)->count;
}

static struct undo *undo_of(unsigned pid, struct set *s)
{
    for (struct undo *u = undos; u; u = u->next)
        if (u->pid == pid && u->set == s)
            return u;
    size_t size = sizeof(struct undo) + s->count * sizeof(int);
    struct undo *u = kmalloc(size);
    if (u) {
        memset(u, 0, size);
        u->next = undos;
        u->pid = pid;
        u->set = s;
        undos = u;
    }
    return u;
}

static void forget(struct undo **p)
{
    struct undo *u = *p;
    *p = u->next;
    kfree(u);
}

// SETVAL and SETALL clear what others would undo, all of it with num < 0.
static void clear_undo(struct set *s, int num)
{
    for (struct undo *u = undos; u; u = u->next)
        for (int i = 0; u->set == s && i < (int)s->count; i++)
            if (num < 0 || i == num)
                u->adjust[i] = 0;
}

// Undo entries go with their set.
void sem_free(struct ipc *ipc)
{
    struct set *s = (struct set *)ipc;
    for (struct undo **p = &undos; *p;)
        if ((*p)->set == s)
            forget(p);
        else
            p = &(*p)->next;
    wake_all(&s->waiters);
    ipc_remove(ipc);
    kfree(s);
}

bool sem_undoing(void) { return undos; }

void sem_exit(unsigned pid)
{
    for (struct undo **p = &undos; *p;) {
        struct undo *u = *p;
        if (u->pid != pid) {
            p = &u->next;
            continue;
        }
        struct set *s = u->set;
        for (unsigned i = 0; i < s->count; i++) {
            if (!u->adjust[i])
                continue;
            int value = s->cells[i].value + u->adjust[i];
            s->cells[i].value = value < 0 ? 0 : value > SEMVMX ? SEMVMX : value;
            s->cells[i].pid = pid;
        }
        s->operated = ipc_now();
        wake_all(&s->waiters);
        forget(p);
    }
}

// Returns 0 once everything is applied, -EAGAIN with the blocking operation in
// *at, or an error. Values change only on success.
static long apply(struct set *s, struct operation *ops, unsigned n, struct undo *undo, unsigned pid, unsigned *at)
{
    long err = 0;
    unsigned done = 0;
    for (; done < n; done++) {
        struct operation *o = &ops[done];
        struct cell *c = &s->cells[o->num];
        *at = done;
        if (!o->op ? c->value != 0 : c->value + o->op < 0)
            err = -EAGAIN;
        else if (c->value + o->op > SEMVMX)
            err = -ERANGE;
        else if (o->flags & SEM_UNDO) {
            int adjust = undo->adjust[o->num] - o->op;
            if (adjust < -SEMVMX - 1 || adjust > SEMVMX)
                err = -ERANGE;
            else
                undo->adjust[o->num] = adjust;
        }
        if (err)
            break;
        c->value += o->op;
    }
    while (err && done--) {
        s->cells[ops[done].num].value -= ops[done].op;
        if (ops[done].flags & SEM_UNDO)
            undo->adjust[ops[done].num] += ops[done].op;
    }
    for (unsigned i = 0; !err && i < n; i++)
        s->cells[ops[i].num].pid = pid;
    return err;
}

static long operate(struct task *t, uint64_t *a, bool timed)
{
    static struct operation ops[SEMOPM]; // under the kernel lock
    struct space *mm = &t->proc->mm->space;
    size_t n = (unsigned)a[2];
    long timeout[2];
    if (!n || (int)a[0] < 0)
        return -EINVAL;
    if (n > SEMOPM)
        return -E2BIG;
    if (copy_from_user(mm, ops, a[1], n * sizeof *ops))
        return -EFAULT;
    timed = timed && a[3];
    if (timed && copy_from_user(mm, timeout, a[3], sizeof timeout))
        return -EFAULT;
    struct set *s = (struct set *)ipc_find(sets, a[0]);
    if (!s) { // possibly removed while this call slept
        long err = t->progress ? -EIDRM : -EINVAL;
        t->progress = 0;
        return err;
    }
    bool alter = false, undo = false;
    for (size_t i = 0; i < n; i++) {
        if (ops[i].num >= s->count)
            return -EFBIG;
        alter |= ops[i].op != 0;
        undo |= (ops[i].flags & SEM_UNDO) != 0;
    }
    if (!ipc_access(t, &s->ipc, alter ? 2 : 4))
        return -EACCES;
    struct undo *u = undo ? undo_of(t->proc->pid, s) : NULL;
    if (undo && !u)
        return -ENOMEM;
    unsigned at = 0;
    long err = apply(s, ops, n, u, t->proc->pid, &at);
    if (err == -EAGAIN && !(ops[at].flags & IPC_NOWAIT)) {
        long result = ipc_sleep(t, &s->waiters, timed ? timeout : NULL);
        // Remember that the set existed, and what this call waits for.
        t->progress = t->state == WAITING ? 2 + 2 * ops[at].num + !ops[at].op : 0;
        return result;
    }
    t->progress = 0;
    if (!err) {
        s->operated = ipc_now();
        if (alter)
            wake_all(&s->waiters);
    }
    return err;
}

// Tasks waiting for a larger value, or with zero set for zero.
static long waiting(struct set *s, unsigned num, bool zero)
{
    long n = 0;
    for (struct task *t = s->waiters.head; t; t = t->wait_next)
        n += t->progress == 2 + 2 * num + zero;
    return n;
}

struct sem_state { // struct semid64_ds
    struct ipc_perm perm;
    SEM_TIMES;
    unsigned long count, unused[2];
};

static long control(struct task *t, uint64_t *a)
{
    enum { GETPID = 11, GETVAL, GETALL, GETNCNT, GETZCNT, SETVAL, SETALL, SEM_STAT, SEM_INFO, SEM_STAT_ANY };
    static unsigned short values[SEMMSL];
    struct space *mm = &t->proc->mm->space;
    int num = a[1], cmd = a[2];
    if (cmd == IPC_INFO || cmd == SEM_INFO) {
        // semmap, semmni, semmns, semmnu, semmsl, semopm, semume, semusz, semvmx, semaem
        int info[10] = {IPC_SLOTS * SEMMSL, IPC_SLOTS, IPC_SLOTS * SEMMSL, IPC_SLOTS * SEMMSL, SEMMSL, SEMOPM,
                        SEMOPM, 0, SEMVMX, SEMVMX};
        if (cmd == SEM_INFO) {
            info[7] = info[9] = 0;
            for (unsigned i = 0; i < IPC_SLOTS; i++)
                if (sets->slot[i]) {
                    info[7]++;
                    info[9] += ((struct set *)sets->slot[i])->count;
                }
        }
        return copy_to_user(mm, a[3], info, sizeof info) ? -EFAULT : ipc_highest(sets);
    }
    bool index = cmd == SEM_STAT || cmd == SEM_STAT_ANY;
    struct set *s = index ? (struct set *)(a[0] < IPC_SLOTS ? sets->slot[a[0]] : NULL)
                          : (struct set *)ipc_find(sets, a[0]);
    if (!s)
        return -EINVAL;
    if (cmd == IPC_RMID || cmd == IPC_SET) {
        struct sem_state in;
        if (cmd == IPC_SET && copy_from_user(mm, &in, a[3], sizeof in))
            return -EFAULT;
        if (!ipc_owner(t, &s->ipc))
            return -EPERM;
        if (cmd == IPC_SET) {
            int err = ipc_update(t, &s->ipc, &in.perm);
            if (err)
                return err;
            s->changed = ipc_now();
            return 0;
        }
        sem_free(&s->ipc);
        return 0;
    }
    if (cmd != SEM_STAT_ANY && !ipc_access(t, &s->ipc, cmd == SETVAL || cmd == SETALL ? 2 : 4))
        return -EACCES;
    bool one = cmd == GETPID || cmd == GETVAL || cmd == GETNCNT || cmd == GETZCNT || cmd == SETVAL;
    if (one && (num < 0 || num >= (int)s->count))
        return -EINVAL;
    switch (cmd) {
    case IPC_STAT: case SEM_STAT: case SEM_STAT_ANY: {
        struct sem_state out = {
            .perm = ipc_shown(t, &s->ipc), .operated = s->operated, .changed = s->changed, .count = s->count};
        return copy_to_user(mm, a[3], &out, sizeof out) ? -EFAULT : index ? s->ipc.id : 0;
    }
    case GETPID: return pid_out(t, s->cells[num].pid);
    case GETVAL: return s->cells[num].value;
    case GETNCNT: return waiting(s, num, false);
    case GETZCNT: return waiting(s, num, true);
    case GETALL:
        for (unsigned i = 0; i < s->count; i++)
            values[i] = s->cells[i].value;
        return copy_to_user(mm, a[3], values, s->count * sizeof *values) ? -EFAULT : 0;
    case SETVAL:
        if ((int)a[3] < 0 || (int)a[3] > SEMVMX)
            return -ERANGE;
        clear_undo(s, num);
        s->cells[num] = (struct cell){a[3], t->proc->pid};
        break;
    case SETALL:
        if (copy_from_user(mm, values, a[3], s->count * sizeof *values))
            return -EFAULT;
        for (unsigned i = 0; i < s->count; i++)
            if (values[i] > SEMVMX)
                return -ERANGE;
        clear_undo(s, -1);
        for (unsigned i = 0; i < s->count; i++)
            s->cells[i] = (struct cell){values[i], t->proc->pid};
        break;
    default: return -EINVAL;
    }
    s->changed = ipc_now();
    wake_all(&s->waiters);
    return 0;
}

long sem_call(struct task *t, uint64_t *a)
{
    sets = ipc_tables(t, IPC_SEM);
    switch (a[8]) {
    case SYS_semget:
        // Zero is fine for a set that exists.
        return (int)a[1] < 0 ? -EINVAL : ipc_get(t, sets, a[0], a[2], (int)a[1], make, size_of);
    case SYS_semctl: return control(t, a);
    default: return operate(t, a, a[8] == SYS_semtimedop);
    }
}

void sem_proc(struct task *t)
{
    sets = ipc_tables(t, IPC_SEM);
    emit("       key      semid perms      nsems   uid   gid  cuid  cgid      otime      ctime\n");
    for (unsigned i = 0; i < IPC_SLOTS; i++) {
        struct set *s = (struct set *)sets->slot[i];
        if (s)
            emit("%u %u %o %u %u %u %u %u %l %l\n", (unsigned)s->ipc.perm.key, (unsigned)s->ipc.id,
                 (uint64_t)s->ipc.perm.mode, s->count, uid_out(t, s->ipc.perm.uid), gid_out(t, s->ipc.perm.gid),
                 uid_out(t, s->ipc.perm.cuid), gid_out(t, s->ipc.perm.cgid), (uint64_t)s->operated,
                 (uint64_t)s->changed);
    }
}
