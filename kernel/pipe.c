// Page-backed 64 KiB pipes. Each shared open description contributes
// one endpoint until its last descriptor disappears.
#include <kernel/sysno.h>
#include <kernel/signal.h>
#include <kernel/pipe.h>
#define SLOTS (PAGE_SIZE / sizeof(char *))

// One table page: page pointers for up to 1 MiB, then the packet ring.
static struct packet *packet(struct channel *c, unsigned i)
{
    return (struct packet *)(c->pages + PIPE_MAX / PAGE_SIZE) + i;
}
#define PACKETS ((SLOTS - PIPE_MAX / PAGE_SIZE) * sizeof(char *) / sizeof(struct packet))

static void table_free(char **pages, size_t capacity)
{
    for (size_t i = 0; i < capacity / PAGE_SIZE; i++)
        if (pages[i])
            free_pages(physical(pages[i]), 1);
    free_pages(physical(pages), 1);
}

static char **table_new(size_t capacity)
{
    uintptr_t table = alloc_pages(1);
    if (!table)
        return NULL;
    char **pages = memset(direct(table), 0, PAGE_SIZE);
    for (size_t i = 0; i < capacity / PAGE_SIZE; i++) {
        uintptr_t pa = alloc_pages(1);
        if (!pa) {
            table_free(pages, capacity);
            return NULL;
        }
        pages[i] = direct(pa);
    }
    return pages;
}

static void destroy(struct channel *c)
{
    table_free(c->pages, c->capacity);
    kfree(c);
}

static struct channel *channel_new(void)
{
    struct channel *c = kmalloc(sizeof *c);
    if (!c)
        return NULL;
    static unsigned serial;
    *c = (struct channel){.id = ++serial, .capacity = PIPE_CAPACITY,
                          .pages = table_new(PIPE_CAPACITY)};
    if (!c->pages) {
        kfree(c);
        return NULL;
    }
    return c;
}

static unsigned packet_limit(struct channel *c)
{
    return c->capacity / PAGE_SIZE < PACKETS ? c->capacity / PAGE_SIZE : PACKETS;
}

// Writable means that an atomic write cannot block, as with Linux page slots.
static bool room(struct channel *c)
{
    return c->capacity - c->used >= PIPE_ATOMIC && c->packets < packet_limit(c);
}

// Wakes sleepers after data came or went, whoever moved it, and counts edges.
void pipe_changed(struct channel *c)
{
    uint64_t end = c->consumed + c->used;
    bool full = !room(c);
    unsigned events = (end != c->told ? POLL_IN : 0) | (c->full && !full ? POLL_OUT : 0);
    c->told = end;
    c->full = full;
    wake_all(&c->changes);
    edge(&c->edges, events);
}

// Bytes this description may add now.
size_t pipe_room(struct file *f)
{
    struct channel *c = f->pipe;
    return (f->flags & DIRECT) && c->packets == packet_limit(c) ? 0 : c->capacity - c->used;
}

// The caller checked pipe_room. Packet mode closes a packet every page.
static void grown(struct file *f, size_t n)
{
    struct channel *c = f->pipe;
    if (f->flags & DIRECT)
        *packet(c, (c->first + c->packets++) % PACKETS) =
            (struct packet){c->consumed + c->used, c->consumed + c->used + n};
    c->used += n;
}

void pipe_put(struct file *f, const void *data, size_t n)
{
    struct channel *c = f->pipe;
    for (size_t done = 0; done < n;) {
        size_t pos = (c->head + c->used + done) % c->capacity;
        size_t part = PAGE_SIZE - pos % PAGE_SIZE;
        if (part > n - done)
            part = n - done;
        memcpy(c->pages[pos / PAGE_SIZE] + pos % PAGE_SIZE, (const char *)data + done, part);
        done += part;
    }
    grown(f, n);
}

void pipe_peek(struct channel *c, size_t offset, void *data, size_t n)
{
    for (size_t done = 0; done < n;) {
        size_t pos = (c->head + offset + done) % c->capacity;
        size_t part = PAGE_SIZE - pos % PAGE_SIZE;
        if (part > n - done)
            part = n - done;
        memcpy((char *)data + done, c->pages[pos / PAGE_SIZE] + pos % PAGE_SIZE, part);
        done += part;
    }
}

void pipe_drop(struct channel *c, size_t n)
{
    c->head = (c->head + n) % c->capacity;
    c->used -= n;
    c->consumed += n;
    while (c->packets && packet(c, c->first)->end <= c->consumed) {
        c->first = (c->first + 1) % PACKETS;
        c->packets--;
    }
}

// F_SETPIPE_SZ rounds up to a power of two pages, as on Linux.
long pipe_resize(struct file *f, unsigned long want)
{
    struct channel *c = f->pipe;
    if ((unsigned)want > 1u << 31)
        return -EINVAL;
    size_t capacity = PAGE_SIZE;
    while (capacity < (unsigned)want)
        capacity *= 2;
    if (capacity > PIPE_MAX)
        return -EPERM;
    if (c->busy || c->used > capacity || c->packets > capacity / PAGE_SIZE)
        return -EBUSY;
    char **pages = table_new(capacity);
    if (!pages)
        return -ENOMEM;
    memcpy(pages + PIPE_MAX / PAGE_SIZE, c->pages + PIPE_MAX / PAGE_SIZE,
           PAGE_SIZE - PIPE_MAX / PAGE_SIZE * sizeof *pages);
    for (size_t i = 0; i < c->used; i += PAGE_SIZE)
        pipe_peek(c, i, pages[i / PAGE_SIZE], c->used - i < PAGE_SIZE ? c->used - i : PAGE_SIZE);
    table_free(c->pages, c->capacity);
    c->pages = pages;
    c->capacity = capacity;
    c->head = 0;
    pipe_changed(c);
    return capacity;
}

void pipe_release(struct file *f)
{
    struct channel *c = f->pipe;
    if ((f->flags & 3) != 1)
        c->readers--;
    if (f->flags & 3)
        c->writers--;
    wake_all(&c->changes);
    edge(&c->edges, POLL_ALL);
    if (!c->readers && !c->writers) {
        if (f->entry)
            f->entry->node->fifo = NULL;
        destroy(c);
    }
}

long pipe_create(struct task *t, uintptr_t addr, unsigned flags)
{
    if (flags & ~(CLOEXEC | NONBLOCK | DIRECT))
        return -EINVAL;
    struct channel *c = channel_new();
    if (!c)
        return -ENOMEM;
    int pair[2];
    for (int i = 0; i < 2; i++) {
        pair[i] = install(t, NULL, flags | i);
        if (pair[i] < 0) {
            if (i)
                close_fd(t, pair[0]);
            destroy(c);
            return pair[i];
        }
    }
    c->readers = c->writers = 1;
    for (int i = 0; i < 2; i++) {
        t->proc->files[pair[i]]->pipe = c;
        t->proc->files[pair[i]]->edges = &c->edges;
    }
    if (copy_to_user(&t->proc->mm->space, addr, pair, sizeof pair)) {
        close_fd(t, pair[0]);
        close_fd(t, pair[1]);
        return -EFAULT;
    }
    return 0;
}

int fifo_open(struct task *t, int fd)
{
    struct file *f = t->proc->files[fd];
    struct inode *n = f->entry->node;
    unsigned mode = f->flags & 3;
    bool nonblock = f->flags & NONBLOCK;
    if (mode == 3 || (mode == 1 && nonblock && (!n->fifo || !n->fifo->readers))) {
        close_fd(t, fd);
        return mode == 3 ? -EINVAL : -ENXIO;
    }
    if (!n->fifo)
        n->fifo = channel_new();
    struct channel *c = f->pipe = n->fifo;
    if (!c) {
        close_fd(t, fd);
        return -ENOMEM;
    }
    f->edges = &c->edges;
    if (mode != 1) {
        c->readers++;
        wake_all(&c->need_reader);
    }
    if (mode) {
        c->writers++;
        c->writer_opens++;
        wake_all(&c->need_writer);
    }
    // A nonblocking reader sees HUP only after a writer has connected.
    if (nonblock && !c->writers)
        f->writer_generation = c->writer_opens;
    else
        f->writer_generation = c->writer_opens - 1;
    edge(&c->edges, POLL_ALL);
    if (!nonblock && (!c->readers || !c->writers))
        sleep_on(t, c->readers ? &c->need_writer : &c->need_reader, 0);
    return fd;
}

bool pipe_paired(struct file *f)
{
    return f->pipe->readers && f->pipe->writers;
}

int pipe_available(struct file *f)
{
    return f->pipe->used;
}

int pipe_events(struct file *f)
{
    struct channel *c = f->pipe;
    unsigned mode = f->flags & 3;
    int events = 0;
    if (mode != 1) {
        if (c->used)
            events |= 1;
        if (!c->writers && (!f->entry || f->writer_generation != c->writer_opens))
            events |= 16;
    }
    if (mode) {
        if (room(c))
            events |= 4;
        if (!c->readers)
            events |= 8;
    }
    return events;
}

struct vec { uintptr_t base; size_t len; };

// Bytes one read may take, up to the next packet boundary.
static size_t span(struct channel *c, bool *whole)
{
    struct packet *p = packet(c, c->first);
    *whole = c->packets && p->start <= c->consumed;
    return !c->packets ? c->used : (*whole ? p->end : p->start) - c->consumed;
}

// Reimport on SVC restart. Scratch is private to the IRQ-masked syscall.
// Commit one pipe page at a time so a bad pointer leaves it unconsumed.
long pipe_io(struct task *t, struct file *f, uint64_t *a)
{
    static struct vec vec[1024];
    bool write = !(a[8] & 1);
    if ((f->flags & 3) == (write ? 0u : 1u))
        return -EBADF;
    size_t count = 1, n = 0;
    if (a[8] >= SYS_readv) {
        count = a[2];
        if (count > 1024)
            return -EINVAL;
        if (count && stable_from_user(t, vec, a[1], count * sizeof *vec))
            return -EFAULT;
    } else
        vec[0] = (struct vec){a[1], a[2]};
    for (size_t i = 0; i < count; i++) {
        if (vec[i].len > INT64_MAX - n)
            return -EINVAL;
        n += vec[i].len;
    }
    struct channel *c = f->pipe;
    long done = t->progress;
    size_t index = 0, offset = done;
    if (c->busy && n) { // a splice is parked on the disk with this data
        sleep_on(t, &c->changes, 0);
        return 0;
    }
    while ((size_t)done < n) {
        if (write && !c->readers) {
            signal_direct(t, (struct siginfo){.signo=13, .pid=t->proc->pid});
            return done ? done : -EPIPE;
        }
        if (!write && !c->used && (!c->writers || done))
            break;
        bool packets = write && (f->flags & DIRECT), whole = false;
        size_t avail = write ? pipe_room(f) : span(c, &whole);
        size_t need = !write ? 1 : packets && n - done > PAGE_SIZE ? PAGE_SIZE :
            packets || (!done && n <= PIPE_ATOMIC) ? n - done : 1;
        if (avail < need) {
            if (f->flags & NONBLOCK)
                return done ? done : -EAGAIN;
            t->progress = done;
            sleep_on(t, &c->changes, 0);
            return 0;
        }
        size_t pos = (c->head + (write ? c->used : 0)) % c->capacity;
        size_t batch = n - done;
        if (batch > avail)
            batch = avail;
        if (batch > PAGE_SIZE)
            batch = PAGE_SIZE;
        size_t copied = 0;
        while (copied < batch) {
            while (offset >= vec[index].len)
                offset -= vec[index++].len;
            size_t part = PAGE_SIZE - pos % PAGE_SIZE;
            if (part > batch - copied)
                part = batch - copied;
            if (part > vec[index].len - offset)
                part = vec[index].len - offset;
            char *data = c->pages[pos / PAGE_SIZE] + pos % PAGE_SIZE;
            uintptr_t p = vec[index].base + offset;
            int err = write ? copy_from_user(&t->proc->mm->space, data, p, part)
                            : copy_to_user(&t->proc->mm->space, p, data, part);
            if (err)
                return done && copy_later(t, done) ? REPLAY : done ? done : err;
            pos = (pos + part) % c->capacity;
            offset += part;
            copied += part;
        }
        if (write)
            grown(f, batch);
        else // a short read discards the rest of its packet
            pipe_drop(c, whole ? avail : batch);
        done += batch;
        pipe_changed(c);
        if (whole)
            break;
    }
    return done;
}

unsigned pipe_id(struct file *f) { return f->pipe->id; }
