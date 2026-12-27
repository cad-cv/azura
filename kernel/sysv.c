// Identifiers, permissions and blocking for System V IPC.
#include <kernel/sysno.h>
#include <kernel/ipc.h>

struct ipcns init_ipcns = {.ns = {1, NS_IPC, 0xefffffff, &init_userns, NULL}};

struct ipc_table *ipc_tables(struct task *t, unsigned kind)
{
    return &((struct ipcns *)t->ns->of[NS_IPC])->tables[kind];
}

struct ns *ipcns_new(struct userns *owner)
{
    struct ipcns *n = kmalloc(sizeof *n);
    if (!n)
        return NULL;
    memset(n, 0, sizeof *n);
    ns_new(&n->ns, NS_IPC, owner);
    return &n->ns;
}

void ipcns_free(struct ns *ns)
{
    static void (*const destroy[])(struct ipc *) = {shm_free, sem_free, msg_free};
    for (unsigned kind = 0; kind < 3; kind++)
        for (unsigned i = 0; i < IPC_SLOTS; i++) {
            struct ipc *p = ((struct ipcns *)ns)->tables[kind].slot[i];
            if (p)
                destroy[kind](p);
        }
}

struct ipc_perm ipc_shown(struct task *t, const struct ipc *p)
{
    struct ipc_perm m = p->perm;
    m.uid = uid_out(t, m.uid);
    m.gid = gid_out(t, m.gid);
    m.cuid = uid_out(t, m.cuid);
    m.cgid = gid_out(t, m.cgid);
    return m;
}

static bool powerful(struct task *t, enum capability cap)
{
    return ns_capable(t, t->ns->of[NS_IPC]->owner, cap);
}

long ipc_now(void)
{
    return (monotonic_ns() + realtime_offset()) / 1000000000;
}

struct ipc *ipc_find(struct ipc_table *t, int id)
{
    struct ipc *p = id < 0 ? NULL : t->slot[id % IPC_SLOTS];
    return p && p->id == id ? p : NULL;
}

// mask is 4 to read and 2 to write, as in one octal digit of the mode.
bool ipc_access(struct task *t, struct ipc *p, unsigned mask)
{
    if (powerful(t, CAP_IPC_OWNER))
        return true;
    struct ipc_perm *m = &p->perm;
    bool group = t->egid == m->gid || t->egid == m->cgid;
    for (unsigned i = 0; i < t->ngroups; i++)
        group |= t->supplementary[i] == m->gid || t->supplementary[i] == m->cgid;
    unsigned shift = t->euid == m->uid || t->euid == m->cuid ? 6 : group ? 3 : 0;
    return ((m->mode >> shift) & mask) == mask;
}

bool ipc_owner(struct task *t, struct ipc *p)
{
    return t->euid == p->perm.uid || t->euid == p->perm.cuid || powerful(t, CAP_SYS_ADMIN);
}

int ipc_update(struct task *t, struct ipc *p, const struct ipc_perm *from)
{
    unsigned uid = uid_in(t, from->uid), gid = gid_in(t, from->gid);
    if (uid == UINT32_MAX || gid == UINT32_MAX)
        return -EINVAL;
    p->perm.uid = uid;
    p->perm.gid = gid;
    p->perm.mode = (p->perm.mode & ~0777u) | (from->mode & 0777);
    return 0;
}

// The caller frees the object.
void ipc_remove(struct ipc *p)
{
    p->home->slot[p->id % IPC_SLOTS] = NULL;
}

int ipc_highest(struct ipc_table *t)
{
    int i = IPC_SLOTS - 1;
    while (i > 0 && !t->slot[i])
        i--;
    return i;
}

// have tells the size of an existing object, a larger request fails.
long ipc_get(struct task *t, struct ipc_table *table, int key, unsigned flags, uint64_t size, ipc_create *make,
             uint64_t (*have)(struct ipc *))
{
    unsigned free = IPC_SLOTS;
    for (unsigned i = IPC_SLOTS; i--;) {
        struct ipc *p = table->slot[i];
        if (!p)
            free = i;
        if (!p || !key || p->perm.key != key)
            continue;
        if ((flags & 01000) && (flags & 02000)) // IPC_CREAT and IPC_EXCL
            return -EEXIST;
        // Each requested class must allow what its digit asks for.
        if (!ipc_access(t, p, (flags >> 6 | flags >> 3 | flags) & 6))
            return -EACCES;
        return size > have(p) ? -EINVAL : p->id;
    }
    if (key && !(flags & 01000))
        return -ENOENT;
    if (free == IPC_SLOTS)
        return -ENOSPC;
    struct ipc *p = NULL;
    long err = make(t, &p, size);
    if (err)
        return err;
    // Identifiers stay positive.
    table->seq = (table->seq + 1) & 0x7fff;
    p->perm = (struct ipc_perm){.key = key, .uid = t->euid, .gid = t->egid, .cuid = t->euid, .cgid = t->egid,
                                .mode = flags & 0777, .seq = table->seq};
    p->id = table->seq * IPC_SLOTS + free;
    p->home = table;
    table->slot[free] = p;
    return p->id;
}

// Sleep and start the call over. Its deadline survives in the task, a signal
// always ends it with EINTR.
long ipc_sleep(struct task *t, struct wait_queue *q, const long *timeout)
{
    uint64_t now = monotonic_ns();
    if (timeout && !t->deadline) {
        if (timeout[0] < 0 || (unsigned long)timeout[1] >= 1000000000)
            return -EINVAL;
        t->deadline = timeout[0] > INT64_MAX / 2000000000 ? INT64_MAX : now + timeout[0] * 1000000000UL + timeout[1];
    }
    if (t->deadline && t->deadline <= now)
        return -EAGAIN;
    long first = t->saved->x[0];
    t->saved->pc -= CALL_SIZE;
    t->sleeping = IPC;
    sleep_on(t, q, t->deadline);
    return first;
}

long sysv_call(struct task *t, uint64_t *a)
{
    long result = a[8] <= SYS_msgsnd ? msg_call(t, a) : a[8] <= SYS_semop ? sem_call(t, a) : shm_call(t, a);
    if (t->state != WAITING)
        t->deadline = 0;
    return result;
}
