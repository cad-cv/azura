// Virtio input for QEMU virt. Other drivers use input_register, input_event and
// input_flush. input_sys.c shows the devices in sysfs.
#include "input.h"

#define devices input_devices
#define count input_count
struct input_device devices[DEVICES];
unsigned count;

static unsigned query(struct input_device *d, unsigned sel, unsigned sub, void *out, unsigned size)
{
    volatile unsigned char *cfg = d->virtio.config;
    cfg[0] = sel;
    cfg[1] = sub;
    unsigned n = cfg[2];
    if (n > size)
        n = size;
    for (unsigned i = 0; i < n; i++)
        ((unsigned char *)out)[i] = cfg[8 + i];
    return n;
}

static bool bit(unsigned char *map, unsigned i) { return map[i / 8] & (1u << (i % 8)); }

void input_init(void)
{
    for (unsigned at = 0; count < DEVICES;) {
        struct input_device *d = devices + count;
        if (!virtio_find(&d->virtio, VIRTIO_INPUT, &at))
            break;
        if (!virtio_queue(&d->virtio, 0, QUEUE, d->desc, &d->avail, &d->used))
            continue;
        d->used_slot = true;
        query(d, 1, 0, d->name, 128);
        query(d, 3, 0, d->id, sizeof d->id);
        query(d, 0x10, 0, d->prop, sizeof d->prop);
        d->bits[0][0] = 1; // EV_SYN
        for (unsigned type = 1; type <= 3; type++)
            if (query(d, 0x11, type, d->bits[type], 128))
                d->bits[0][0] |= 1u << type;
        for (unsigned i = 0; i < 64; i++)
            if (bit(d->bits[3], i))
                query(d, 0x12, i, &d->abs[i].min, 20);
        for (unsigned i = 0; i < QUEUE; i++) {
            d->desc[i].addr = physical(&d->buffers[i]);
            d->desc[i].len = sizeof(struct packet);
            d->desc[i].flags = 2;
            d->avail.ring[i] = i;
        }
        barrier();
        d->avail.idx = QUEUE;
        barrier();
        count++;
        virtio_start(&d->virtio);
        virtio_notify(&d->virtio, 0);
    }
}

static void publish(struct input_device *d, struct packet p)
{
    if (p.type == 1 && p.code < sizeof d->keys * 8) {
        unsigned mask = 1u << (p.code % 8);
        if (p.value)
            d->keys[p.code / 8] |= mask;
        else
            d->keys[p.code / 8] &= ~mask;
    }
    if (p.type == 3 && p.code < 64)
        d->abs[p.code].value = p.value;
    uint64_t ns = monotonic_ns();
    d->ring[d->head++ % EVENTS] = (struct event){0, ns, p}; // input_read makes the date
}

bool input_irq(unsigned id)
{
    bool found = false;
    for (unsigned i = 0; i < count; i++) {
        struct input_device *d = devices + i;
        if (!id || d->virtio.irq != id)
            continue;
        virtio_ack(&d->virtio);
        uint16_t end = d->used.idx, next = d->avail.idx;
        barrier();
        while (d->seen != end) {
            unsigned at = d->seen++ % QUEUE;
            unsigned index = d->used.ring[at].id;
            if (index >= QUEUE)
                continue;
            if (d->used.ring[at].len == sizeof(struct packet))
                publish(d, d->buffers[index]);
            d->avail.ring[next++ % QUEUE] = index;
        }
        barrier();
        d->avail.idx = next;
        virtio_notify(&d->virtio, 0);
        wake_all(&d->wait);
        edge(&d->edges, POLL_IN);
        found = true;
    }
    return found;
}

int input_nodes(struct dentry *root)
{
    if (!count)
        return 0;
    struct dentry *dir = create(root, "input", DIR | 0755, NULL);
    if (!dir)
        return -ENOMEM;
    for (unsigned i = 0; i < count; i++) {
        if (!devices[i].used_slot)
            continue;
        char name[] = "event0";
        name[5] += i;
        struct dentry *node = create(dir, name, CHR | 0660, NULL);
        if (!node)
            return -ENOMEM;
        node->node->device = EVDEV;
        node->node->fdnum = i;
        node->node->pid = devices[i].generation;
        node->node->gid = 23; // input
    }
    return 0;
}

void input_proc(void)
{
    for (unsigned i = 0; i < count; i++) {
        struct input_device *d = devices + i;
        if (!d->used_slot)
            continue;
        emit("I: Bus=%04x Vendor=%04x Product=%04x Version=%04x\n"
             "N: Name=\"%s\"\nH: Handlers=event%u\nB: EV=%x\n\n",
             (uint64_t)d->id[0], (uint64_t)d->id[1], (uint64_t)d->id[2], (uint64_t)d->id[3],
             d->name, i, (uint64_t)(d->bits[0][0] | d->bits[0][2] << 16));
    }
}

// Private data of an open file: which clock dates its events, and whether
// EVIOCREVOKE took the device away, as a seat manager does.
#define CLOCK(f) ((uintptr_t)(f)->driver & 3)
enum { REAL, MONOTONIC, BOOT, REVOKED = 4 };

// A node outlives its device while it is open. Its slot may be in use again.
static struct input_device *device(struct file *f)
{
    struct inode *n = f->entry->node;
    struct input_device *d = devices + n->fdnum;
    return d->used_slot && d->generation == n->pid && !((uintptr_t)f->driver & REVOKED) ? d : NULL;
}

long input_head(struct file *f)
{
    struct input_device *d = device(f);
    return d ? d->head : 0;
}

struct edges *input_edges(struct file *f) { return &devices[f->entry->node->fdnum].edges; }

int input_events(struct file *f)
{
    struct input_device *d = device(f);
    return !d ? POLL_ERR | POLL_HUP : d->head != f->pos ? POLL_IN : 0;
}

long input_read(struct task *t, struct file *f, uintptr_t out, size_t len, bool partial)
{
    struct input_device *d = device(f);
    if (!d)
        return -ENODEV;
    if (len < sizeof(struct event))
        return -EINVAL;
    if (f->pos == d->head) {
        if (partial || (f->flags & NONBLOCK))
            return -EAGAIN;
        sleep_on(t, &d->wait, 0);
        return 0;
    }
    long done = 0;
    while (f->pos < d->head && len >= sizeof(struct event)) {
        long next = f->pos + 1;
        struct event e;
        if (d->head - f->pos > EVENTS) {
            next = d->head - EVENTS;
            e = d->ring[next % EVENTS];
            e.data = (struct packet){0, 3, 0}; // SYN_DROPPED
        } else
            e = d->ring[f->pos % EVENTS];
        uint64_t ns = e.usec + (CLOCK(f) == REAL ? realtime_offset() : 0);
        e.sec = ns / 1000000000;
        e.usec = ns / 1000 % 1000000;
        if (copy_to_user(&t->proc->mm->space, out + done, &e, sizeof e))
            return done ? done : -EFAULT;
        f->pos = next;
        done += sizeof e;
        len -= sizeof e;
    }
    return done;
}

int input_ioctl(struct space *s, struct file *f, unsigned cmd, uintptr_t out)
{
    struct input_device *d = device(f);
    if (!d)
        return -ENODEV;
    unsigned version = 0x10001;
    if (cmd == 0x40044590) // EVIOCGRAB, advisory only
        return 0;
    if (cmd == 0x40044591) { // EVIOCREVOKE, for good
        if (out)
            return -EINVAL;
        f->driver = (void *)((uintptr_t)f->driver | REVOKED);
        wake_all(&d->wait);
        edge(&d->edges, POLL_IN | POLL_HUP);
        return 0;
    }
    if (cmd == 0x400445a0) { // EVIOCSCLOCKID
        int clock;
        if (copy_from_user(s, &clock, out, 4))
            return -EFAULT;
        if (clock != 0 && clock != 1 && clock != 7)
            return -EINVAL;
        f->driver = (void *)(uintptr_t)(clock == 7 ? BOOT : clock);
        f->pos = d->head; // drops what has the old dates
        return 0;
    }
    if (cmd == 0x80084503) { // EVIOCGREP
        static const unsigned repeat[] = {250, 33};
        return d->bits[0][2] & 0x10 ? copy_to_user(s, out, repeat, 8) : -ENOSYS;
    }
    if (cmd == 0x80044501)
        return copy_to_user(s, out, &version, 4);
    if (cmd == 0x80084502)
        return copy_to_user(s, out, d->id, 8);
    if ((cmd & 0xc000ff00) != 0x80004500)
        return -ENOTTY;
    unsigned nr = cmd & 255, size = (cmd >> 16) & 0x3fff;
    const void *data;
    unsigned n;
    if (nr == 6) {
        data = d->name;
        n = length(d->name) + 1;
    } else if (nr == 9) {
        data = d->prop;
        n = sizeof d->prop;
    } else if (nr == 0x18) {
        data = d->keys;
        n = sizeof d->keys;
    } else if (nr == 7 || nr == 8) {
        return -ENOENT; // no physical path, no unique name
    } else if (nr >= 0x19 && nr <= 0x1b) {
        static const unsigned char off[8]; // LEDs, sounds and switches, there are none
        data = off;
        n = sizeof off;
    } else if (nr >= 0x20 && nr <= 0x3f) {
        static const unsigned sizes[] = {8, 96, 8, 8};
        static const unsigned char none[16]; // of the other types
        data = nr < 0x24 ? d->bits[nr - 0x20] : none;
        n = nr < 0x24 ? sizes[nr - 0x20] : nr == 0x35 ? 16 : 8;
    } else if (nr >= 0x40 && nr < 0x80) {
        unsigned axis = nr - 0x40;
        if (!bit(d->bits[3], axis))
            return -EINVAL;
        return copy_to_user(s, out, &d->abs[axis], size < 24 ? size : 24);
    } else
        return -ENOTTY;
    if (n > size)
        n = size;
    return copy_to_user(s, out, data, n) ? -EFAULT : (int)n;
}

static void add_node(struct dentry *root, const void *arg)
{
    unsigned i = *(const unsigned *)arg;
    char name[] = "input/event0";
    name[11] += i;
    struct dentry *d;
    if (devfs_node(root, name, CHR | 0660, 23, EVDEV, i))
        return;
    for (d = root->children; d && !same(d->name, "input"); d = d->next) {
    }
    for (d = d ? d->children : NULL; d; d = d->next)
        if (d->node->fdnum == i)
            d->node->pid = devices[i].generation;
}

static void drop_node(struct dentry *root, const void *arg)
{
    char name[] = "input/event0";
    name[11] += *(const unsigned *)arg;
    devfs_unlink(root, name, EVDEV);
}

int input_register(const struct input_info *info)
{
    unsigned i = 0;
    while (i < count && devices[i].used_slot)
        i++;
    if (i == DEVICES)
        return -1;
    struct input_device *d = devices + i;
    unsigned generation = d->generation + (i < count);
    struct wait_queue wait = d->wait;
    struct edges edges = d->edges; // old descriptions still count with these
    memset(d, 0, sizeof *d);
    d->wait = wait;
    d->edges = edges;
    d->generation = generation;
    d->used_slot = true;
    memcpy(d->name, info->name, sizeof info->name);
    memcpy(d->id, info->id, sizeof d->id);
    for (unsigned type = 0; type < 4; type++)
        memcpy(d->bits[type], info->bits[type], sizeof info->bits[type]);
    d->abs[0].max = info->abs_max[0];
    d->abs[1].max = info->abs_max[1];
    if (i == count)
        count++;
    devfs_each(add_node, &i);
    sysfs_each(input_appear, &i);
    input_announce(i, "add");
    return i;
}

void input_unregister(int id)
{
    unsigned i = id;
    input_announce(i, "remove");
    sysfs_each(input_vanish, &i);
    devices[i].used_slot = false;
    devfs_each(drop_node, &i);
    wake_all(&devices[i].wait);
    edge(&devices[i].edges, POLL_IN | POLL_HUP);
}

void input_event(int id, unsigned type, unsigned code, int value)
{
    publish(devices + id, (struct packet){type, code, value});
}

void input_flush(int id)
{
    input_event(id, 0, 0, 0);
    wake_all(&devices[id].wait);
    edge(&devices[id].edges, POLL_IN);
}
