// Memory without a name: shared_memory backs MAP_SHARED|MAP_ANONYMOUS and the
// segments of shmget. Their pages belong to an ordinary sparse memory inode.
#include <kernel/sysno.h>
#include <kernel/ipc.h>

struct segment {
    struct ipc ipc;
    struct dentry *file;
    size_t size;
    long attached, detached, changed;
    unsigned creator, last;
};
static struct ipc_table *segments; // of the caller's namespace, set by every call
static struct superblock memory = {.kind = SHMFS, .dev = 1};
#define SHM_DEST 01000
#define SHM_LOCKED 02000

struct dentry *shared_memory(size_t size)
{
    struct dentry *d = create(NULL, "", REG | 0600, NULL);
    if (!d)
        return NULL;
    d->node->sb = &memory;
    d->removed = true;
    if (resize(d->node, size)) {
        release(d);
        return NULL;
    }
    return d;
}

static void destroy(struct segment *g)
{
    ipc_remove(&g->ipc);
    g->file->node->arg = 0;
    release(g->file);
    kfree(g);
}

// The inode knows its segment, in whatever namespace that is.
static struct segment *segment_of(struct inode *n)
{
    return n->sb == &memory ? (struct segment *)n->arg : NULL;
}

// The last mapping of this inode is going away.
void shm_detached(struct inode *n)
{
    struct segment *g = segment_of(n);
    if (g && (g->ipc.perm.mode & SHM_DEST))
        destroy(g);
}

// What maps shows for a mapping without a file.
const char *shared_name(struct inode *n)
{
    static char name[] = "/SYSV00000000 (deleted)";
    struct segment *g = segment_of(n);
    if (!g)
        return "/dev/zero (deleted)";
    unsigned key = g->ipc.perm.key;
    for (int i = 12; i > 4; i--, key >>= 4)
        name[i] = "0123456789abcdef"[key & 15];
    return name;
}

void shm_free(struct ipc *p)
{
    destroy((struct segment *)p);
}

static long make(struct task *t, struct ipc **out, uint64_t size)
{
    if (!size || size > ram_size)
        return -EINVAL;
    struct segment *g = kmalloc(sizeof *g);
    if (!g)
        return -ENOMEM;
    *g = (struct segment){.size = size, .changed = ipc_now(), .creator = t->proc->pid};
    if (!(g->file = shared_memory(size))) {
        kfree(g);
        return -ENOMEM;
    }
    g->file->node->arg = (uintptr_t)g;
    *out = &g->ipc;
    return 0;
}

static uint64_t size_of(struct ipc *p)
{
    return ((struct segment *)p)->size;
}

static size_t present(struct segment *g)
{
    size_t n = 0;
    for (size_t pos = 0; pos < g->size; pos += PAGE_SIZE)
        n += chunk_present(g->file->node, pos);
    return n;
}

static long attach_segment(struct task *t, uint64_t *a)
{
    struct segment *g = (struct segment *)ipc_find(segments, a[0]);
    unsigned flags = a[2];
    uintptr_t addr = a[1];
    struct space *s = &t->proc->mm->space;
    bool readonly = flags & 010000, replace = flags & 040000;
    if (!g)
        return -EINVAL;
    if (addr % PAGE_SIZE) {
        if (!(flags & 020000)) // SHM_RND
            return -EINVAL;
        addr &= ~(PAGE_SIZE - 1);
    }
    if (!addr && (replace || a[1]))
        return -EINVAL;
    if (!ipc_access(t, &g->ipc, readonly ? 4 : 6))
        return -EACCES;
    if ((t->proc->mm->mdwe & 1) && !readonly && (flags & 0100000))
        return -EACCES;
    size_t len = (g->size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (addr) {
        if (addr > USER_TOP - len || (!replace && !region_vacant(s->root, addr, addr + len)))
            return -EINVAL;
    } else if (!(addr = vm_hole(s, 0, len)))
        return -ENOMEM;
    struct region r = {.start = addr, .end = addr + len, .file = g->file, .kind = MAPPING,
                       .prot = (readonly ? 1 : 3) | (flags & 0100000 ? 4 : 0),
                       .flags = R_SHARED | R_NORESERVE | (readonly ? R_RDONLY : 0) | t->proc->mm->lock_future};
    // Replacing the last mapping of a removed segment frees the segment.
    struct dentry *file = g->file;
    g->attached = ipc_now();
    g->last = t->proc->pid;
    retain(file);
    bool ok = region_map(s, &r);
    release(file);
    if (!ok)
        return -ENOMEM;
    if (r.flags & R_LOCKED)
        t->populate = (struct range){r.start, r.end};
    return addr;
}

// A mapping may have been split, so take every piece of the segment that is
// still where shmat put it.
static long detach_segment(struct task *t, uintptr_t addr)
{
    struct space *s = &t->proc->mm->space;
    struct region *r = addr % PAGE_SIZE ? NULL : region_find(s->root, addr);
    struct segment *g = r && r->file && r->start == addr && !r->offset ? segment_of(r->file->node) : NULL;
    if (!g)
        return -EINVAL;
    struct dentry *file = r->file;
    size_t size = g->size;
    g->detached = ipc_now();
    g->last = t->proc->pid;
    for (uintptr_t va = addr; (r = region_after(s->root, va)) && r->start < addr + size;) {
        va = r->end;
        if (r->file == file && r->start - addr == r->offset && !region_unmap(s, r->start, r->end))
            return -ENOMEM;
    }
    return 0;
}

struct shm_state { // struct shmid64_ds
    struct ipc_perm perm;
    size_t size;
    long attached, detached, changed;
    int creator, last;
    unsigned long users, unused[2];
};

static long control(struct task *t, uint64_t *a)
{
    struct space *s = &t->proc->mm->space;
    unsigned cmd = a[1];
    if (cmd == IPC_INFO) {
        unsigned long info[9] = {ram_size, 1, IPC_SLOTS, IPC_SLOTS, ram_size / PAGE_SIZE};
        return copy_to_user(s, a[2], info, sizeof info) ? -EFAULT : ipc_highest(segments);
    }
    if (cmd == 14) { // SHM_INFO
        struct { int used, pad; unsigned long total, resident, swapped, tries, hits; } info = {0};
        for (unsigned i = 0; i < IPC_SLOTS; i++) {
            struct segment *g = (struct segment *)segments->slot[i];
            if (!g)
                continue;
            info.used++;
            info.total += (g->size + PAGE_SIZE - 1) / PAGE_SIZE;
            info.resident += present(g);
        }
        return copy_to_user(s, a[2], &info, sizeof info) ? -EFAULT : ipc_highest(segments);
    }
    bool index = cmd == 13 || cmd == 15; // SHM_STAT and SHM_STAT_ANY take a slot
    struct segment *g = index ? (struct segment *)(a[0] < IPC_SLOTS ? segments->slot[a[0]] : NULL)
                              : (struct segment *)ipc_find(segments, a[0]);
    if (!g)
        return -EINVAL;
    if (cmd == IPC_STAT || index) {
        if (cmd != 15 && !ipc_access(t, &g->ipc, 4))
            return -EACCES;
        struct shm_state out = {ipc_shown(t, &g->ipc), g->size, g->attached, g->detached, g->changed,
                                pid_out(t, g->creator), pid_out(t, g->last), g->file->node->maps, {0}};
        return copy_to_user(s, a[2], &out, sizeof out) ? -EFAULT : index ? g->ipc.id : 0;
    }
    if (cmd == 11 || cmd == 12) { // SHM_LOCK and SHM_UNLOCK, never swapped anyway
        if (!ipc_owner(t, &g->ipc))
            return -EPERM;
        g->ipc.perm.mode = cmd == 11 ? g->ipc.perm.mode | SHM_LOCKED : g->ipc.perm.mode & ~SHM_LOCKED;
        return 0;
    }
    if (cmd != IPC_RMID && cmd != IPC_SET)
        return -EINVAL;
    struct shm_state in;
    if (cmd == IPC_SET && copy_from_user(s, &in, a[2], sizeof in))
        return -EFAULT;
    if (!ipc_owner(t, &g->ipc))
        return -EPERM;
    if (cmd == IPC_SET) {
        int err = ipc_update(t, &g->ipc, &in.perm);
        if (err)
            return err;
        g->changed = ipc_now();
    } else if (g->file->node->maps) {
        // Nobody can find it by key again, the last detach destroys it.
        g->ipc.perm.key = 0;
        g->ipc.perm.mode |= SHM_DEST;
    } else
        destroy(g);
    return 0;
}

long shm_call(struct task *t, uint64_t *a)
{
    segments = ipc_tables(t, IPC_SHM);
    switch (a[8]) {
    case SYS_shmget: return ipc_get(t, segments, a[0], a[2], a[1], make, size_of);
    case SYS_shmctl: return control(t, a);
    case SYS_shmat: return attach_segment(t, a);
    default: return detach_segment(t, a[0]);
    }
}

void shm_proc(struct task *t)
{
    segments = ipc_tables(t, IPC_SHM);
    emit("       key      shmid perms                  size  cpid  lpid nattch   uid   gid  cuid  cgid      atime"
         "      dtime      ctime                   rss                  swap\n");
    for (unsigned i = 0; i < IPC_SLOTS; i++) {
        struct segment *g = (struct segment *)segments->slot[i];
        if (!g)
            continue;
        struct ipc_perm shown = ipc_shown(t, &g->ipc), *m = &shown;
        emit("%u %u %o %l %u %u %u %u %u %u %u %l %l %l %l 0\n", (unsigned)m->key, (unsigned)g->ipc.id,
             (uint64_t)m->mode, g->size, pid_out(t, g->creator), pid_out(t, g->last), g->file->node->maps, m->uid,
             m->gid, m->cuid, m->cgid, (uint64_t)g->attached, (uint64_t)g->detached, (uint64_t)g->changed,
             present(g) * PAGE_SIZE);
    }
}
