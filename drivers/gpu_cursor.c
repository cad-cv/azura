// Cursor queue of virtio-gpu. gpu_cursor_init sets it up before the device
// starts, gpu_cursor posts a new picture or position.
#include "gpu.h"
#include <kernel/virtio.h>

#define QUEUE 16
static struct virtio *device;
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
static struct command {
    uint32_t type, flags;
    uint64_t fence;
    uint32_t context, ring;
    uint32_t scanout, x, y, pad;
    uint32_t resource, hot_x, hot_y, pad2;
} commands[QUEUE];
_Static_assert(sizeof(struct command) == 56, "virtio_gpu_update_cursor");

void gpu_cursor_init(struct virtio *v)
{
    if (virtio_queue(v, 1, QUEUE, desc, &avail, &used))
        device = v;
}

// The device takes commands in order, so slots are free in order as well.
bool gpu_cursor(unsigned resource, uint32_t x, uint32_t y, uint32_t hot_x, uint32_t hot_y, bool move)
{
    uint64_t end = monotonic_ns() + 100000000;
    if (!device)
        return false;
    while ((uint16_t)(avail.idx - used.idx) >= QUEUE)
        if (monotonic_ns() > end)
            return false;
    unsigned at = avail.idx % QUEUE;
    commands[at] = (struct command){.type = 0x300 + move, .x = x, .y = y, .resource = resource,
                                    .hot_x = hot_x, .hot_y = hot_y};
    desc[at].addr = physical(&commands[at]);
    desc[at].len = sizeof commands[at];
    avail.ring[at] = at;
    barrier();
    avail.idx++;
    virtio_notify(device, 1);
    return true;
}
