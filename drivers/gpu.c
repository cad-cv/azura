// virtio-gpu control queue and host resources. Setup commands are polled,
// gpu_flush runs in the background and reports to drm_flushed from gpu_irq.
#include "gpu.h"
#include <kernel/boot.h>
#include <kernel/virtio.h>

#define QUEUE 64
#define CHAIN 3 // command, optional entry list, reply
#define SLOTS (QUEUE / CHAIN)
enum { INFO = 0x100, CREATE, UNREF, SCANOUT, FLUSH, TRANSFER, ATTACH };

struct gpu_state gpu;
static struct virtio device;
static unsigned resources;
static struct {
    uint64_t addr;
    uint32_t len;
    uint16_t flags, next;
} desc[QUEUE] __attribute__((aligned(16)));
static volatile struct {
    uint16_t flags, idx, ring[QUEUE], event;
} avail __attribute__((aligned(4)));
static volatile struct {
    uint16_t flags, idx;
    struct { uint32_t id, len; } ring[QUEUE];
    uint16_t event;
} used __attribute__((aligned(4)));
static uint16_t seen;
static bool dead; // the device stopped answering and may still read its buffers

struct header {
    uint32_t type, flags;
    uint64_t fence;
    uint32_t context, ring;
};
struct command {
    struct header head;
    union {
        struct { uint32_t id, format, width, height; } create;
        struct { uint32_t id, count; } attach; // and unref
        struct { struct rect r; uint32_t scanout, id; } scanout;
        struct { struct rect r; uint32_t id, pad; } flush;
        struct { struct rect r; uint64_t offset; uint32_t id, pad; } transfer;
    };
};
static struct slot {
    struct command command;
    struct {
        struct header head;
        struct { struct rect r; uint32_t enabled, flags; } modes[16];
    } reply;
    uint64_t token;
    bool active;
} slots[SLOTS] __attribute__((aligned(64)));
static unsigned background; // transfers and flushes in flight

static void reap(void)
{
    while (seen != used.idx) {
        barrier();
        struct slot *s = &slots[used.ring[seen++ % QUEUE].id / CHAIN % SLOTS];
        if (!s->active)
            continue; // not ours, the device chooses the id
        s->active = false;
        if (s->command.head.type == TRANSFER || s->command.head.type == FLUSH)
            background--;
        if (s->reply.head.type >= 0x1200)
            klog(KERN_WARN, "gpu: command %x failed with %x", s->command.head.type, s->reply.head.type);
        if (s->token)
            drm_flushed(s->token);
    }
}

static void link(unsigned at, const void *data, unsigned size, unsigned flags)
{
    desc[at].addr = physical(data);
    desc[at].len = size;
    desc[at].flags = flags;
    desc[at].next = at + 1;
}

// extra holds the entries of ATTACH and follows the command in its chain.
static struct slot *submit(struct command *c, const void *extra, unsigned size, uint64_t token)
{
    uint64_t end = monotonic_ns() + 1000000000;
    struct slot *s = slots;
    if (dead)
        return NULL;
    while (s->active)
        if (++s == slots + SLOTS) {
            s = slots;
            reap();
            if (monotonic_ns() > end) {
                dead = true;
                return NULL;
            }
        }
    unsigned head = (s - slots) * CHAIN, at = head;
    s->command = *c;
    s->token = token;
    s->active = true;
    s->reply.head.type = 0;
    link(at++, &s->command, extra ? sizeof(struct header) + 8 : sizeof s->command, 1);
    if (extra)
        link(at++, extra, size, 1);
    link(at, &s->reply, sizeof s->reply, 2);
    avail.ring[avail.idx % QUEUE] = head;
    barrier();
    avail.idx++;
    virtio_notify(&device, 0);
    return s;
}

// The device answers from another host thread, usually within microseconds.
static struct slot *run(struct command *c, const void *extra, unsigned size)
{
    struct slot *s = submit(c, extra, size, 0);
    uint64_t end = monotonic_ns() + 2000000000;
    while (s && s->active) {
        reap();
        if (s->active && monotonic_ns() > end) {
            klog(KERN_ERR, "gpu: command %x timed out", c->head.type);
            dead = true;
            return NULL;
        }
    }
    return s && s->reply.head.type >> 8 == 0x11 ? s : NULL;
}

bool gpu_attach(struct gpu_buffer *b)
{
    struct { uint64_t addr; uint32_t len, pad; } *list;
    b->resource = ++resources;
    struct command c = {.head.type = CREATE,
                        .create = {b->resource, b->format, b->stride / 4, b->height}};
    list = kmalloc((b->frames ? b->pages : 1) * sizeof *list);
    if (!list)
        return false;
    unsigned count = 0;
    for (size_t i = 0; b->frames && i < b->pages; i++) {
        if (count && list[count - 1].addr + list[count - 1].len == b->frames[i])
            list[count - 1].len += PAGE_SIZE;
        else {
            list[count].addr = b->frames[i];
            list[count].pad = 0;
            list[count++].len = PAGE_SIZE;
        }
    }
    if (!b->frames) {
        list[0].addr = b->base;
        list[0].len = b->pages * PAGE_SIZE;
        list[0].pad = 0;
        count = 1;
    }
    bool ok = run(&c, NULL, 0);
    if (ok) {
        c = (struct command){.head.type = ATTACH, .attach = {b->resource, count}};
        ok = run(&c, list, count * sizeof *list);
        if (!ok)
            gpu_detach(b);
    }
    if (!dead)
        kfree(list);
    return ok;
}

// Unreferencing also detaches the backing, so the frames are free afterwards.
void gpu_detach(struct gpu_buffer *b)
{
    struct command c = {.head.type = UNREF, .attach = {b->resource, 0}};
    run(&c, NULL, 0);
}

void gpu_blank(void)
{
    struct command c = {.head.type = SCANOUT};
    run(&c, NULL, 0);
}

// flip also makes r the scanout, between the copy and the update.
bool gpu_flush(const struct gpu_buffer *b, struct rect r, bool flip, uint64_t token)
{
    struct command c = {.head.type = TRANSFER, .transfer = {
        r, (uint64_t)r.y * b->stride + r.x * 4, b->resource, 0}};
    if (!submit(&c, NULL, 0, 0))
        return false;
    background++;
    c = (struct command){.head.type = SCANOUT, .scanout = {r, 0, b->resource}};
    if (flip && !submit(&c, NULL, 0, 0))
        return false;
    c = (struct command){.head.type = FLUSH, .flush = {r, b->resource, 0}};
    if (!submit(&c, NULL, 0, token))
        return false;
    background++;
    return true;
}

bool gpu_upload(const struct gpu_buffer *b)
{
    struct command c = {.head.type = TRANSFER, .transfer = {{0, 0, b->width, b->height}, 0, b->resource, 0}};
    background++; // reap counts every transfer
    return run(&c, NULL, 0);
}

bool gpu_busy(void) { return background; }

static void read_display(void)
{
    struct command c = {.head.type = INFO};
    struct slot *s = run(&c, NULL, 0);
    struct rect r = s ? s->reply.modes[0].r : (struct rect){0};
    if (r.width < 64 || r.height < 64 || r.width > 8192 || r.height > 8192)
        return;
    gpu.width = r.width;
    gpu.height = r.height;
}

bool gpu_irq(unsigned id)
{
    if (!gpu.present || id != device.irq)
        return false;
    virtio_ack(&device);
    reap();
    if (*virtio_config(&device, 0) & 1) { // the display changed
        *virtio_config(&device, 4) = 1;
        gpu.changes++;
        drivers_pending = true;
    }
    return true;
}

void gpu_work(void)
{
    static unsigned handled;
    if (handled != gpu.changes) {
        handled = gpu.changes;
        read_display();
        klog(KERN_INFO, "gpu: display is now %ux%u", gpu.width, gpu.height);
        drm_hotplug();
    }
}

bool gpu_active(void)
{
    return gpu.present;
}

void gpu_tick(void)
{
    if (!gpu.present)
        return;
    drm_tick();
    gpu_fb_tick();
}

bool gpu_init(void)
{
    for (unsigned at = 0; !gpu.present && virtio_find(&device, VIRTIO_GPU, &at);) {
        if (!virtio_queue(&device, 0, QUEUE, desc, &avail, &used))
            continue;
        gpu_cursor_init(&device);
        virtio_start(&device);
        gpu.present = true;
    }
    if (!gpu.present)
        return false;
    gpu.width = 1024;
    gpu.height = 768;
    read_display();
    klog(KERN_INFO, "gpu: virtio 2D, display %ux%u irq=%u", gpu.width, gpu.height, device.irq);
    gpu_fb_init();
    drm_init();
    return true;
}
