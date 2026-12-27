// Poll a modern virtio entropy device, or ask the CPU where there is none. What
// a caller leaves serves later small requests, mostly AT_RANDOM in exec, and
// random_word for the kernel.
#include <kernel/virtio.h>
#include <kernel/vfs.h>
#include <kernel/smp.h>
#include <kernel/spin.h>
static struct virtio device;
static bool ready, searched;
static struct {
    uint64_t addr;
    uint32_t len;
    uint16_t flags, next;
} desc __attribute__((aligned(16)));
static volatile struct {
    uint16_t flags, idx, ring, event;
} avail;
static volatile struct {
    uint16_t flags, idx;
    uint32_t id, len;
    uint16_t event;
} used;
#define SLOWLY 256 // bytes at once from the CPU
static unsigned char bytes[PAGE_SIZE] __attribute__((aligned(8)));
static unsigned char arriving[PAGE_SIZE] __attribute__((aligned(8))); // the device fills it while bytes is in use
static bool pending;
static unsigned left; // unread bytes at the start of the buffer, each used once

static bool init(void)
{
    if (searched)
        return false;
    searched = this_cpu()->current; // before the first task the buses may not be up yet
    for (unsigned at = 0; virtio_find(&device, VIRTIO_RNG, &at);) {
        if (!virtio_queue(&device, 0, 1, &desc, &avail, &used))
            continue;
        avail.flags = 1; // no interrupt
        desc.addr = physical(arriving);
        desc.flags = 2;
        device.irq = 0;
        virtio_start(&device);
        return ready = true;
    }
    return false;
}

static void ask(void)
{
    desc.len = sizeof arriving;
    barrier();
    avail.idx++;
    virtio_notify(&device, 0);
    pending = true;
}

static int refill(bool wait)
{
    left = 0;
    if (!ready && !init()) {
        if (!cpu_random(bytes, SLOWLY))
            return -ENODEV;
        left = SLOWLY;
        return 0;
    }
    if (!pending)
        ask();
    uint64_t deadline = monotonic_ns() + 1000000000;
    while (used.idx != avail.idx) {
        if (!wait)
            return -EAGAIN;
        if (monotonic_ns() >= deadline)
            return -EIO;
    }
    barrier();
    pending = false;
    unsigned n = used.len;
    if (!n || n > sizeof bytes)
        return -EIO;
    memcpy(bytes, arriving, n);
    memset(arriving, 0, n);
    left = n;
    ask();
    return 0;
}

bool random_word(uint32_t *to)
{
    if (left < sizeof *to && refill(true))
        return false;
    left -= sizeof *to;
    memcpy(to, bytes + left, sizeof *to);
    memset(bytes + left, 0, sizeof *to);
    return true;
}

// Sharers of the kernel lock take turns, but not for every program that starts.
// Its holder looks for the device.
bool random_bytes(void *to, size_t len)
{
    static struct spin turn;
    static struct { unsigned char bytes[508]; unsigned left; } own[MAX_CPUS];
    unsigned id = this_cpu()->id, n = own[id].left;
    if (n < len) {
        spin_lock(&turn, RANK_PAGES);
        if (left < sizeof own[id].bytes && (searched || cpu_exclusive()))
            refill(true);
        n = left < sizeof own[id].bytes ? left : sizeof own[id].bytes;
        left -= n;
        memcpy(own[id].bytes, bytes + left, n);
        memset(bytes + left, 0, n);
        spin_unlock(&turn);
    }
    bool ok = n >= len;
    if (ok) {
        n -= len;
        memcpy(to, own[id].bytes + n, len);
        memset(own[id].bytes + n, 0, len);
    }
    own[id].left = n;
    return ok;
}

// A call fills the whole request, as on Linux, unless part of the buffer is bad.
// The kernel lock is held all the while, so a huge one is cut short.
#define MOST ((1UL << 25) - 1) // what older Linux gave a read of /dev/urandom

long random_read(struct space *s, uintptr_t dst, size_t len, unsigned flags)
{
    if (flags & ~7U || (flags & 6) == 6)
        return -EINVAL;
    if (len > MOST)
        len = MOST;
    size_t done = 0;
    while (done < len) {
        // GRND_NONBLOCK is about the first bytes, not about the length.
        int none = left ? 0 : refill(done || !(flags & 1));
        if (none)
            return done ? (long)done : none;
        size_t n = PAGE_SIZE - (dst + done) % PAGE_SIZE; // a bad page costs nothing before it
        if (n > len - done)
            n = len - done;
        if (n > left)
            n = left;
        left -= n;
        int err = copy_to_user(s, dst + done, bytes + left, n);
        memset(bytes + left, 0, n);
        if (err)
            return done ? (long)done : -EFAULT;
        done += n;
    }
    return done;
}
