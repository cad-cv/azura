// A USB or NVMe disk in place of virtio-blk. With no other volume the first disk takes
// over the block cache, so that ext4 on /dev/sda mounts like on /dev/vda. On a
// partitioned disk this is the first partition with ext4, without any the disk
// stays raw. root=/dev/sdXN names the only one to take, also next to virtio-blk, and
// root=PARTUUID= finds a partition whatever its disk is called.
#include "store.h"
#include <kernel/disk.h>
#include <kernel/boot.h>

static struct store *volume;
static struct store_part *carrier; // what the volume covers
static struct request {
    bool active;
    unsigned op;
    size_t block;
    uint64_t order;
    uintptr_t pages[DISK_SEGMENTS];
    unsigned count;
} requests[DISK_SLOTS];
static unsigned current;
static uint64_t orders;

static void submit(unsigned slot, unsigned op, size_t block, void *const *pages, unsigned count)
{
    struct request *r = &requests[slot];
    *r = (struct request){.active = true, .op = op, .block = block, .count = count, .order = ++orders};
    for (unsigned i = 0; i < count; i++)
        r->pages[i] = physical(pages[i]);
    if (volume)
        store_next(volume);
    else
        drivers_pending = true; // fails from volume_work, never in here
}

static bool pick(struct store *d)
{
    struct request *r = NULL;
    for (unsigned i = 0; i < DISK_SLOTS; i++)
        if (requests[i].active && (!r || requests[i].order < r->order))
            r = &requests[i];
    if (!r)
        return false;
    current = r - requests;
    d->op = r->op == READ_BLOCK ? SCSI_READ : r->op == WRITE_BLOCK ? SCSI_WRITE : SCSI_FLUSH;
    d->at = carrier->info.start + r->block * PAGE_SIZE;
    d->segments = r->count;
    for (unsigned i = 0; i < r->count; i++)
        d->data[i] = (struct segment){r->pages[i], PAGE_SIZE};
    return true;
}

static void finished(struct store *d, bool ok)
{
    (void)d;
    requests[current].active = false;
    disk_finish(current, !ok);
}

void volume_work(void)
{
    for (unsigned i = 0; !volume && i < DISK_SLOTS; i++)
        if (requests[i].active) {
            requests[i].active = false;
            disk_finish(i, 1);
        }
}

// The part of drivers_work that may run while disk_owner is parked and waits
// for one of these requests: recover from errors, give up on a removed disk.
void volume_rescue(void)
{
    if (volume) {
        if (volume->port->rescue)
            volume->port->rescue(volume);
    }
    volume_work();
}

static void poll(void)
{
    xhci_poll();
    volume_rescue();
}

static void size_node(struct dentry *root, const void *name)
{
    for (struct dentry *d = root->children; d; d = d->next)
        if (d->node->device == VDA && same(d->name, name))
            d->node->size = disk_blocks * PAGE_SIZE;
}

static void add_node(struct dentry *root, const void *name)
{
    if (!devfs_node(root, name, 0060660, 6, VDA, 0))
        size_node(root, name);
}

void volume_grown(void)
{
    disk_blocks = carrier->info.size / PAGE_SIZE;
    devfs_each(size_node, disk_name);
}

static void drop_node(struct dentry *root, const void *name)
{
    devfs_unlink(root, name, VDA);
}

// A mounted file system or unsaved blocks may only go back to their own disk.
static void detach_volume(struct store *d)
{
    (void)d;
    volume = NULL;
    disk_blocks = 0;
    devfs_each(drop_node, disk_name);
    volume_work();
    cache_drop();
}

static struct store_part *choose(struct store *d)
{
    if (*root_uuid || (*root_name && !same(root_name, "vda"))) { // the only disk that counts
        for (struct store_part *p = d->parts; p < d->parts + PARTS; p++)
            if (p->info.size && same(*root_uuid ? p->uuid : p->info.name, *root_uuid ? root_uuid : root_name))
                return p;
        return NULL;
    }
    bool divided = false;
    for (struct store_part *p = d->parts + 1; p < d->parts + PARTS; p++) {
        if (p->info.size < 1 << 20)
            continue;
        divided = true;
        const unsigned char *super = d->port->peek(d, p->info.start / d->sector);
        if (super && super[1080] == 0x53 && super[1081] == 0xef)
            return p;
    }
    return divided ? NULL : d->parts;
}

const struct store_part *volume_part(void)
{
    return volume ? carrier : NULL;
}

bool volume_attach(struct store *d)
{
    static const struct store_user user = {pick, finished, detach_volume};
    static const struct disk_lower lower = {.submit = submit, .poll = poll, .slots = DISK_SLOTS};
    if (disk_blocks || disk_mounted() || cache_resident() || d->size < PAGE_SIZE ||
        !(carrier = choose(d)))
        return false;
    if (!d->port->lower)
        d->user = &user;
    volume = d;
    carrier->info.stats = &disk_stats;
    disk_info = &carrier->info;
    disk_lower = d->port->lower ? d->port->lower : &lower;
    disk_slots = disk_lower->slots;
    disk_blocks = carrier->info.size / PAGE_SIZE;
    devfs_each(add_node, disk_name);
    return true;
}
