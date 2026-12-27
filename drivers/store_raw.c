// Raw access to a disk like /dev/sda and its partitions, through a small cache of 32 KiB chunks.
// Written chunks go out at once, fsync waits for them and flushes the device.
#include "store.h"
#include <kernel/disk.h>

// The oldest one. Swapped pages would be too many for the chunks.
static bool pick_swap(struct store *d)
{
    struct swap_job *j = NULL;
    for (struct swap_job *i = d->swaps; i < d->swaps + SWAP_JOBS; i++)
        if (i->count && (!j || i->order < j->order))
            j = i;
    if (!(d->swapping = j))
        return false;
    d->op = j->op == READ_BLOCK ? SCSI_READ : SCSI_WRITE;
    d->at = j->at;
    d->segments = j->count;
    for (unsigned i = 0; i < j->count; i++)
        d->data[i] = (struct segment){j->pages[i], PAGE_SIZE};
    return true;
}

static void end_swap(struct swap_job *j, bool ok)
{
    void (*done)(void *, bool) = j->done;
    j->count = 0;
    done(j->arg, ok);
}

static void store_swap(const struct cdev *c, unsigned op, size_t offset, void *const *pages, unsigned count,
                       void (*done)(void *, bool), void *arg)
{
    const struct store_part *p = (const struct store_part *)c;
    struct store *d = p->store;
    struct swap_job *j = d->swaps;
    static uint64_t orders;
    if (!d->live) {
        done(arg, false);
        return;
    }
    while (j->count)
        j++;
    *j = (struct swap_job){.at = p->info.start + offset, .op = op, .count = count, .order = ++orders,
                           .done = done, .arg = arg};
    for (unsigned i = 0; i < count; i++)
        j->pages[i] = physical(pages[i]);
    store_next(d);
}

static size_t bytes(struct store *d, struct chunk *c)
{
    size_t left = d->size - c->index * CHUNK;
    return left < CHUNK ? left : CHUNK;
}

// Reads block somebody, so they win. Then the oldest change goes out.
static bool pick(struct store *d)
{
    struct chunk *best = NULL;
    for (struct chunk *c = d->chunks; c < d->chunks + CHUNKS; c++) {
        if (c->reading) {
            best = c;
            break;
        }
        if (c->dirty && (!best || c->since < best->since))
            best = c;
    }
    if (!best && pick_swap(d)) // swapon reads what mkswap has just written
        return true;
    d->swapping = NULL;
    d->job = best;
    d->segments = 0;
    if (!best) {
        d->op = SCSI_FLUSH;
        d->flushing = d->wanted;
        return d->wanted > d->flushes;
    }
    d->op = best->reading ? SCSI_READ : SCSI_WRITE;
    if (!best->reading) {
        best->dirty = false;
        best->writing = true;
    }
    d->at = best->index * CHUNK;
    d->data[d->segments++] = (struct segment){best->pa, bytes(d, best)};
    return true;
}

static void finished(struct store *d, bool ok)
{
    if (d->swapping) {
        struct swap_job *j = d->swapping;
        d->swapping = NULL;
        end_swap(j, ok);
        return;
    }
    struct chunk *c = d->job;
    if (d->op == SCSI_READ) {
        c->reading = false;
        c->valid = ok;
        c->failed = !ok;
    } else if (d->op == SCSI_WRITE) {
        c->writing = false;
        d->write_failed |= !ok; // the next fsync reports it
    } else {
        d->flushes = d->flushing;
        d->flush_failed |= !ok;
    }
    wake_all(&d->wait);
}

static struct store_part *part_of(struct file *f)
{
    return (struct store_part *)cdev_of(f->entry->node);
}

static struct store *opened(struct file *f)
{
    struct store *d = part_of(f)->store;
    return d->live && (uintptr_t)f->driver == d->generation ? d : NULL;
}

static int store_open(struct file *f)
{
    struct store *d = part_of(f)->store;
    f->driver = (void *)(uintptr_t)d->generation;
    return d->live && part_of(f)->info.size ? 0 : -ENXIO;
}

static struct chunk *find(struct store *d, size_t index)
{
    struct chunk *oldest = NULL;
    for (struct chunk *c = d->chunks; c < d->chunks + CHUNKS; c++) {
        if ((c->valid || c->reading || c->failed) && c->index == index)
            return c;
        if (!c->reading && !c->writing && !c->dirty && (!oldest || c->used < oldest->used))
            oldest = c;
    }
    if (oldest) {
        oldest->index = index;
        oldest->used = ++d->clock; // or the next search takes it before its data is used
        oldest->valid = oldest->failed = false;
    }
    return oldest;
}

static long store_io(struct task *t, struct file *f, uintptr_t p, size_t len, long *offset,
                     bool partial, bool write)
{
    struct store *d = opened(f);
    if (!d)
        return -EIO;
    // f->pos already moved past what an earlier try transferred.
    const struct sys_block *range = &part_of(f)->info;
    size_t done = t->progress, pos = *offset - (offset == &f->pos ? done : 0);
    t->progress = 0;
    if (pos >= range->size)
        return write ? -ENOSPC : 0;
    if (len > range->size - pos)
        len = range->size - pos;
    while (done < len) {
        size_t at = range->start + pos + done, in = at % CHUNK, count = CHUNK - in;
        if (count > len - done)
            count = len - done;
        struct chunk *c = find(d, at / CHUNK);
        if (c && c->failed) {
            c->failed = false;
            break;
        }
        bool blank = c && !c->valid;
        if (blank && !c->reading) {
            if (write && !in && count == bytes(d, c))
                c->valid = true;
            else
                c->reading = true;
            store_next(d);
        }
        if (!c || !c->valid || (write && c->writing)) {
            if (partial) // a vector returns what it has
                break;
            t->progress = done;
            if (offset == &f->pos)
                *offset = pos + done;
            sleep_on(t, &d->wait, 0);
            return 0;
        }
        c->used = ++d->clock;
        struct space *s = &t->proc->mm->space;
        char *data = (char *)direct(c->pa) + in;
        int err = write ? copy_from_user(s, data, p + done, count)
                        : copy_to_user(s, p + done, data, count);
        if (err && blank)
            c->valid = false; // never read, and only partly written
        else if (write) { // even a failed copy may have changed something
            if (!c->dirty)
                c->since = d->clock;
            c->dirty = true;
            store_next(d);
        }
        if (err) {
            if (done && !partial && copy_later(t, done)) {
                if (offset == &f->pos)
                    *offset = pos + done;
                return REPLAY;
            }
            if (done)
                break;
            return err;
        }
        done += count;
    }
    *offset = pos + done;
    return done ? (long)done : partial ? -EAGAIN : -EIO;
}

static long store_read(struct task *t, struct file *f, uintptr_t p, size_t len, long *offset, bool partial)
{
    return store_io(t, f, p, len, offset, partial, false);
}

static long store_write(struct task *t, struct file *f, uintptr_t p, size_t len, long *offset, bool partial)
{
    return store_io(t, f, p, len, offset, partial, true);
}

// progress holds CLEANING plus the clock at the call, then the number of the
// flush that covers it. Changes made meanwhile cannot delay it.
#define CLEANING (1UL << 63)

static int store_sync(struct task *t, struct file *f)
{
    struct store *d = opened(f);
    if (!d)
        return -EIO;
    if (!t->progress)
        t->progress = CLEANING | d->clock;
    if (t->progress & CLEANING) {
        for (struct chunk *c = d->chunks; c < d->chunks + CHUNKS; c++)
            if ((c->dirty || c->writing) && c->since <= (t->progress & ~CLEANING))
                goto wait;
        t->progress = ++d->wanted;
        store_next(d);
    }
    if (d->flushes < t->progress)
        goto wait;
    bool failed = d->write_failed || d->flush_failed;
    d->write_failed = d->flush_failed = false;
    return failed ? -EIO : 0;
wait:
    sleep_on(t, &d->wait, 0);
    return 0;
}

// The one operation of BLKPG that a mounted root needs.
static int resize_part(struct task *t, struct store *d, uintptr_t arg)
{
    struct { int op, flags, len, pad; uint64_t data; } call;
    struct { long start, size; int number; } part;
    struct space *s = &t->proc->mm->space;
    if (!capable(t, CAP_SYS_ADMIN))
        return -EACCES;
    if (copy_from_user(s, &call, arg, sizeof call) || copy_from_user(s, &part, call.data, sizeof part))
        return -EFAULT;
    return call.op == 3 ? part_grow(d, part.number, part.start, part.size) : -EINVAL;
}

static long store_ioctl(struct task *t, struct file *f, unsigned cmd, uintptr_t arg)
{
    struct store *d = opened(f);
    struct space *s = &t->proc->mm->space;
    if (!d)
        return -ENODEV;
    unsigned long size = part_of(f)->info.size, sectors = size / 512;
    int value = cmd == 0x1268 || cmd == 0x127b ? (int)d->sector : 0;
    switch (cmd) {
    case 0x80081272: return copy_to_user(s, arg, &size, sizeof size);     // BLKGETSIZE64
    case 0x1260: return copy_to_user(s, arg, &sectors, sizeof sectors);  // BLKGETSIZE
    case 0x1268: case 0x127b:                                            // sector sizes
    case 0x125e: return copy_to_user(s, arg, &value, sizeof value);      // BLKROGET
    case 0x1261: return store_sync(t, f);                                // BLKFLSBUF
    case 0x1269: return resize_part(t, d, arg);                          // BLKPG
    default: return -ENOTTY;
    }
}

static size_t store_size(const struct cdev *c)
{
    const struct store_part *p = (const struct store_part *)c;
    return p->store->live ? p->info.size : 0;
}

static void drop_chunks(struct store *d)
{
    for (unsigned i = 0; !d->stuck && i < CHUNKS; i++)
        for (size_t k = 0; d->chunks[i].pa && k < CHUNK; k += PAGE_SIZE)
            free_pages(d->chunks[i].pa + k, 1);
}

static void detach_raw(struct store *d)
{
    for (unsigned i = 0; i < PARTS; i++)
        if (d->parts[i].info.size)
            cdev_remove(&d->parts[i].cdev);
    drop_chunks(d);
    d->swapping = NULL;
    for (struct swap_job *j = d->swaps; j < d->swaps + SWAP_JOBS; j++)
        if (j->count)
            end_swap(j, false);
    wake_all(&d->wait);
}

void store_next(struct store *d)
{
    if (d->live && !d->busy && d->user->pick(d)) {
        d->busy = true;
        d->port->start(d);
    }
}

void store_done(struct store *d, bool ok)
{
    d->busy = false;
    d->user->finished(d, ok);
    store_next(d);
}

bool raw_attach(struct store *d)
{
    static const struct store_user user = {pick, finished, detach_raw};
    for (unsigned i = 0; i < CHUNKS; i++)
        if (!(d->chunks[i].pa = alloc_frames(CHUNK / PAGE_SIZE, 1))) {
            drop_chunks(d);
            return false;
        }
    d->user = &user;
    for (struct store_part *p = d->parts; p < d->parts + PARTS; p++) {
        if (!p->info.size || p == volume_part())
            continue;
        p->cdev = (struct cdev){.name = p->name, .mode = 0060660, .gid = 6,
                                .major = p->info.major, .minor = p->info.minor,
                                .open = store_open, .read = store_read, .write = store_write,
                                .ioctl = store_ioctl, .sync = store_sync, .swap = store_swap, .size = store_size};
        cdev_add(&p->cdev);
    }
    return true;
}
