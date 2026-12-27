// Provided buffers of io_uring: groups filled by OP_PROVIDE or read from a ring
// that EL0 shares with the kernel.
#include <kernel/signal.h>
#include <kernel/uring.h>
#include <arch/cpu.h>

#define IDS 65536u
#define MAX_RUNS 65536u // per group, a run costs kernel memory
struct entry { uint64_t addr; unsigned len; uint16_t bid, tail; }; // the tail lives in entry 0
_Static_assert(sizeof(struct entry) == 16, "io_uring_buf");

static struct group *find(struct ring *r, unsigned id)
{
    struct group *g = r->groups;
    while (g && g->id != id)
        g = g->next;
    return g;
}

static struct group *make(struct ring *r, unsigned id)
{
    struct group *g = kmalloc(sizeof *g);
    if (!g)
        return NULL;
    *g = (struct group){.next = r->groups, .id = id};
    g->end = &g->runs;
    return r->groups = g;
}

static void drop_run(struct group *g)
{
    struct run *first = g->runs;
    if (!(g->runs = first->next))
        g->end = &g->runs;
    g->nruns--;
    kfree(first);
}

static void drop_group(struct ring *r, struct group *g)
{
    struct group **p = &r->groups;
    while (*p != g)
        p = &(*p)->next;
    *p = g->next;
    while (g->runs)
        drop_run(g);
    if (g->mem)
        release(g->mem);
    kfree(g);
}

void uring_drop_groups(struct ring *r)
{
    while (r->groups)
        drop_group(r, r->groups);
}

// Like the registered buffers, a ring in user memory belongs to one process.
static int load(struct request *r, struct group *g, unsigned at, void *to, size_t len)
{
    if (g->mem) {
        const char *p = chunk_fill(g->mem->node, at);
        if (len == 4) // the tail, before the entries that it announces
            *(unsigned *)to = __atomic_load_n((const unsigned *)p, __ATOMIC_ACQUIRE);
        else
            memcpy(to, p, len);
        return 0;
    }
    if (r->ring->buffer_owner != r->owner->proc)
        return -EFAULT;
    return uring_import(r->owner, to, g->user + at, len);
}

int uring_pick(struct request *r, size_t want)
{
    struct group *g = find(r->ring, r->sqe.buf_index);
    uint64_t addr;
    size_t len;
    if (!g)
        return -ENOBUFS;
    if (g->ring) {
        struct entry e;
        unsigned word;
        int err = load(r, g, 12, &word, sizeof word);
        if (err)
            return err;
        sync_loads();
        if ((uint16_t)(word >> 16) == g->head)
            return -ENOBUFS;
        err = load(r, g, (g->head & g->mask) * sizeof e, &e, sizeof e);
        if (err)
            return err;
        addr = e.addr;
        len = e.len;
        r->bid = e.bid;
    } else {
        if (!g->runs)
            return -ENOBUFS;
        addr = g->runs->addr;
        len = g->runs->len;
        r->bid = g->runs->bid;
    }
    r->one = (struct vector){addr, want && want < len ? want : len};
    r->expect = r->one.len;
    return 0;
}

void uring_spend(struct request *r, size_t used)
{
    struct group *g = find(r->ring, r->sqe.buf_index);
    if (!g)
        return;
    r->cflags |= CQE_BUFFER | (unsigned)r->bid << 16;
    if (!g->ring) {
        struct run *run = g->runs;
        run->addr += run->len;
        run->bid++;
        if (!--run->count)
            drop_run(g);
        return;
    }
    if (g->partial) {
        unsigned at = (g->head & g->mask) * sizeof(struct entry);
        struct { uint64_t addr; unsigned len; } __attribute__((packed)) e;
        if (!load(r, g, at, &e, sizeof e)) {
            size_t n = used < e.len ? used : e.len;
            e.addr += n;
            e.len -= n;
            if (g->mem)
                memcpy(chunk_fill(g->mem->node, at), &e, sizeof e);
            else
                copy_to_user(&r->owner->proc->mm->space, g->user + at, &e, sizeof e);
            if (e.len) {
                r->cflags |= CQE_BUF_MORE;
                return;
            }
        }
    }
    g->head++;
}

long uring_provide(struct request *r)
{
    struct sqe *q = &r->sqe;
    unsigned count = q->fd;
    struct group *g = find(r->ring, q->buf_index);
    if (g && g->ring)
        return -EINVAL;
    if (!g && !(g = make(r->ring, q->buf_index)))
        return -ENOMEM;
    struct run *run = g->nruns < MAX_RUNS ? kmalloc(sizeof *run) : NULL;
    if (!run)
        return -ENOMEM;
    *run = (struct run){NULL, q->addr, q->len, q->off, count};
    *g->end = run;
    g->end = &run->next;
    g->nruns++;
    return 0;
}

long uring_remove(struct request *r)
{
    struct group *g = find(r->ring, r->sqe.buf_index);
    unsigned left = r->sqe.fd;
    if (!g)
        return -ENOENT;
    if (g->ring)
        return -EINVAL;
    while (left && g->runs) {
        struct run *run = g->runs;
        unsigned n = left < run->count ? left : run->count;
        run->addr += (uint64_t)run->len * n;
        run->bid += n;
        left -= n;
        if (!(run->count -= n))
            drop_run(g);
    }
    return r->sqe.fd - left;
}

// IORING_REGISTER_PBUF_RING, its removal and IORING_REGISTER_PBUF_STATUS.
long uring_groups(struct task *t, struct ring *r, unsigned op, uintptr_t arg, unsigned n)
{
    struct { uint64_t addr; unsigned entries; uint16_t id, flags; uint64_t resv[3]; } reg;
    if (n != 1)
        return -EINVAL;
    if (op == 26) {
        struct { unsigned id, head, resv[8]; } status;
        if (uring_import(t, &status, arg, sizeof status))
            return -EFAULT;
        for (unsigned i = 0; i < 8; i++)
            if (status.resv[i])
                return -EINVAL;
        struct group *g = find(r, status.id);
        if (!g || !g->ring)
            return g ? -EINVAL : -ENOENT;
        status.head = g->head;
        return copy_to_user(&t->proc->mm->space, arg, &status, sizeof status);
    }
    if (uring_import(t, &reg, arg, sizeof reg))
        return -EFAULT;
    if (reg.resv[0] || reg.resv[1] || reg.resv[2])
        return -EINVAL;
    struct group *g = find(r, reg.id);
    if (op == 23) {
        if (reg.flags)
            return -EINVAL;
        if (!g || !g->ring)
            return g ? -EINVAL : -ENOENT;
        drop_group(r, g);
        return 0;
    }
    bool mapped = reg.flags & 1;
    if (reg.flags & ~3u)
        return -EINVAL;
    if (!mapped && !reg.addr)
        return -EFAULT;
    if (mapped ? reg.addr != 0 : reg.addr & (PAGE_SIZE - 1))
        return -EINVAL;
    if (!reg.entries || (reg.entries & (reg.entries - 1)) || reg.entries >= IDS)
        return -EINVAL;
    if (g && (g->ring || g->runs))
        return -EEXIST;
    size_t size = (reg.entries * sizeof(struct entry) + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    struct dentry *mem = NULL;
    if (mapped) {
        if (!(mem = uring_memory(size)))
            return -ENOMEM;
    } else if (reg.addr >= USER_TOP || size > USER_TOP - reg.addr ||
               !region_covers(&t->proc->mm->space, reg.addr, reg.addr + reg.entries * sizeof(struct entry)))
        return -EFAULT;
    else if (!r->buffers && !r->shared)
        r->buffer_owner = t->proc;
    else if (r->buffer_owner != t->proc)
        return -EFAULT;
    if (!g && !(g = make(r, reg.id))) {
        if (mem)
            release(mem);
        return -ENOMEM;
    }
    r->shared |= !mapped;
    g->ring = true;
    g->partial = reg.flags & 2;
    g->mask = reg.entries - 1;
    g->head = 0;
    g->mem = mem;
    g->user = reg.addr;
    return 0;
}

// Rings that the kernel allocated are mapped at 0x80000000 | group << 16.
struct dentry *uring_group_map(struct ring *r, uint64_t offset)
{
    struct group *g = find(r, (offset & ~0xf8000000UL) >> 16);
    return g && g->ring ? g->mem : NULL;
}
