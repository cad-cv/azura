// Modern virtio-blk split queue with up to DISK_SLOTS requests in flight.
#include <kernel/disk.h>
#include <kernel/driver.h>
#include <kernel/boot.h>
#include <kernel/virtio.h>

// Each slot owns a fixed descriptor chain: header, pages, status.
#define CHAIN (DISK_SEGMENTS + 2)
#define DEPTH (DISK_SLOTS * CHAIN)
_Static_assert(DEPTH == 256, "power of two within the QEMU queue limit");
static struct virtio device;
size_t disk_blocks;

static _Alignas(16) struct descriptor {
    uint64_t address;
    uint32_t size;
    uint16_t flags, next;
} descriptors[DEPTH];

static _Alignas(4) struct {
    uint16_t flags, index, ring[DEPTH], event;
} available;

static _Alignas(4) volatile struct {
    uint16_t flags, index;
    uint32_t ring[DEPTH][2];
    uint16_t event;
} used;

static struct slot {
    struct {
        uint32_t type, reserved;
        uint64_t sector;
    } request;

    uint64_t started;
    unsigned count;
    bool active;
    volatile unsigned char status;
} slots[DISK_MOST];

unsigned disk_slots = DISK_SLOTS;
static uint64_t busy_since;
static uint16_t seen;
struct task *disk_poller;
static bool unannounced;
struct disk_stats disk_stats;
// Without virtio-blk a USB disk may carry the volume instead.
const struct disk_lower *disk_lower;
static struct sys_block vda = {"vda", "virtio", .major = 254, .sector = 512, .stats = &disk_stats};
const struct sys_block *disk_info = &vda;

void disk_init(void)
{
    // There is one volume, so another root leaves no room for virtio-blk.
    if (*root_uuid || (*root_name && !same(root_name, "vda")))
        return;
    for (unsigned at = 0; virtio_find(&device, VIRTIO_BLK, &at);) {
        if (!virtio_queue(&device, 0, DEPTH, descriptors, &available, &used))
            continue;
        uint64_t sectors = *virtio_config(&device, 0) | ((uint64_t)*virtio_config(&device, 4) << 32);
        disk_blocks = sectors / 8;
        vda.size = disk_blocks * PAGE_SIZE;
        sysfs_block_add(&vda);
        virtio_start(&device);
        return;
    }
    device.irq = 0;
}

bool disk_full(void)
{
    return disk_stats.inflight == disk_slots;
}

unsigned disk_submit(enum operation op, size_t block, void *const *pages, unsigned count)
{
    unsigned id = 0;
    while (slots[id].active)
        id++;
    struct slot *s = &slots[id];
    s->request.type = op;
    s->request.sector = block * 8;
    s->status = 255;
    s->count = count;
    s->active = true;
    s->started = monotonic_ns();
    if (!disk_stats.inflight++)
        busy_since = s->started;
    if (disk_lower) {
        disk_lower->submit(id, op, block, pages, count);
        unannounced = true;
        return id;
    }
    unsigned head = id * CHAIN;
    struct descriptor *d = &descriptors[head];
    d[0] = (struct descriptor){physical(&s->request), 16, 1, head + 1};
    for (unsigned i = 1; i <= count; i++)
        d[i] = (struct descriptor){physical(pages[i - 1]), PAGE_SIZE, op == READ_BLOCK ? 3 : 1, head + i + 1};
    d[count + 1] = (struct descriptor){physical((void *)&s->status), 1, 2, 0};
    available.ring[available.index % DEPTH] = head;
    barrier();
    available.index++;
    unannounced = true;
    return id;
}

void disk_kick(void)
{
    if (!unannounced)
        return;
    unannounced = false;
    if (disk_lower) {
        if (disk_lower->kick)
            disk_lower->kick();
        return;
    }
    virtio_notify(&device, 0);
}

void disk_finish(unsigned done, unsigned status)
{
    struct slot *s = &slots[done];
    uint64_t now = monotonic_ns();
    unsigned kind = s->request.type == READ_BLOCK ? 0 : s->request.type == WRITE_BLOCK ? 1 : 2;
    disk_stats.ios[kind]++;
    disk_stats.sectors[kind] += s->count * 8;
    disk_stats.ns[kind] += now - s->started;
    if (!--disk_stats.inflight)
        disk_stats.busy_ns += now - busy_since;
    s->active = false;
    if (status)
        klog(KERN_ERR, "%s I/O error op=%u sector=%lu status=%u", disk_name, s->request.type, s->request.sector,
             status);
    cache_complete(done, !status);
}

bool disk_irq(unsigned id)
{
    if (!id || id != device.irq)
        return false;
    virtio_ack(&device);
    while (used.index != seen) {
        barrier();
        unsigned done = used.ring[seen++ % DEPTH][0] / CHAIN;
        disk_finish(done, slots[done].status);
    }
    return true;
}

// The kernel lock is held meanwhile, so give up when an interrupt pays off.
#define SPIN_NS 200000

bool disk_spin(void)
{
    if (disk_lower || !device.irq || !disk_stats.inflight)
        return false;
    uint64_t end = monotonic_ns() + SPIN_NS;
    do {
        for (unsigned i = 0; i < 256; i++) {
            if (used.index != seen) {
                disk_poll();
                return true;
            }
            cpu_relax();
        }
    } while (monotonic_ns() < end);
    return false;
}

void disk_poll(void)
{
    if (disk_lower)
        disk_lower->poll();
    else
        disk_irq(device.irq);
}
