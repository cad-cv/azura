// USB mass storage: SCSI over the bulk-only transport, one command at a time.
// store_next starts what the user of a disk picks, disk_done steps through
// command, data and status, disk_work resets a confused device and retries.
#include "usb_disk.h"
#include <kernel/boot.h>

#define DISKS 4
static struct store disks[DISKS];
static struct store_part parts[DISKS][PARTS];

static void put32(unsigned char *p, uint32_t v)
{
    v = __builtin_bswap32(v);
    memcpy(p, &v, 4);
}

// Returns where the SCSI command goes.
static unsigned char *wrap(struct store *d, unsigned length, bool in, unsigned command)
{
    if (d->uas)
        return uas_wrap(d);
    memset(d->block, 0, 31);
    memcpy(d->block, "USBC", 4);
    d->tag++;
    memcpy(d->block + 4, &d->tag, 4);
    memcpy(d->block + 8, &length, 4);
    d->block[12] = in ? 0x80 : 0;
    d->block[14] = command;
    return d->block + 15;
}

void store_broken(struct store *d)
{
    d->phase = BROKEN;
    usb_request_work(d->usb);
}

static void begin(struct store *d)
{
    unsigned size = 0;
    for (unsigned i = 0; i < d->segments; i++)
        size += d->data[i].size;
    uint64_t lba = d->at / d->sector, blocks = size / d->sector;
    unsigned char *c;
    d->phase = COMMAND;
    d->moving = d->halted = d->lost = false;
    d->cut = false;
    d->started = monotonic_ns();
    if (d->op == SCSI_FLUSH) {
        c = wrap(d, 0, false, 10);
        c[0] = 0x35;
    } else if (lba + blocks <= 1UL << 32) { // READ(10) works everywhere
        c = wrap(d, size, d->op == SCSI_READ, 10);
        c[0] = d->op == SCSI_READ ? 0x28 : 0x2a;
        put32(c + 2, lba);
        c[7] = blocks >> 8;
        c[8] = blocks;
    } else {
        c = wrap(d, size, d->op == SCSI_READ, 16);
        c[0] = d->op == SCSI_READ ? 0x88 : 0x8a;
        put32(c + 2, lba >> 32);
        put32(c + 6, lba);
        put32(c + 10, blocks);
    }
    unsigned pipe = d->uas ? d->command : d->out;
    if (!usb_transfer(d->usb, pipe, &(struct segment){physical(d->block), d->uas ? 32 : 31}, 1))
        store_broken(d);
}

static void complete(struct store *d, bool ok)
{
    d->phase = IDLE;
    d->retries = 0;
    store_done(d, ok);
}

void store_end(struct store *d, bool ok)
{
    // Sense data clears with the next command, so one retry covers a
    // unit attention. Flushing is optional for a device.
    if (!ok && d->op != SCSI_FLUSH && !d->retries++)
        begin(d);
    else
        complete(d, ok || d->op == SCSI_FLUSH); // some devices reject the flush
}

static void status(struct store *d)
{
    d->phase = STATUS;
    // QEMU reports the data before it is done with the command and then forgets
    // a status stage queued meanwhile. Any register read waits for it.
    (void)xhci_port(1);
    if (!usb_transfer(d->usb, d->in, &(struct segment){physical(d->block), 13}, 1))
        store_broken(d);
}

static void disk_done(struct usb_device *u, unsigned dci, unsigned code, unsigned left)
{
    struct store *d = u->data;
    if (d->uas) {
        if (d->phase != IDLE && d->phase != BROKEN)
            uas_done(d, dci, code, left);
        return;
    }
    if (d->phase == IDLE || d->phase == BROKEN ||
        dci != (d->phase == COMMAND || (d->phase == DATA && d->op == SCSI_WRITE) ? d->out : d->in))
        return;
    if (code != CC_SUCCESS && code != CC_SHORT) {
        store_broken(d);
        return;
    }
    if (d->phase == COMMAND && d->op != SCSI_FLUSH) {
        d->phase = DATA;
        if (!usb_transfer(u, d->op == SCSI_READ ? d->in : d->out, d->data, d->segments))
            store_broken(d);
        return;
    }
    if (d->phase != STATUS) {
        d->cut = d->phase == DATA && (left || code == CC_SHORT);
        status(d);
        return;
    }
    uint32_t tag, residue;
    memcpy(&tag, d->block + 4, 4);
    memcpy(&residue, d->block + 8, 4);
    if (left || memcmp(d->block, "USBS", 4) || tag != d->tag || d->block[12] > 1) {
        store_broken(d);
        return;
    }
    store_end(d, !d->block[12] && !residue && !d->cut);
}

// Bulk-only reset recovery, then once more from the start.
static void disk_work(struct usb_device *u)
{
    struct store *d = u->data;
    if (d->phase != BROKEN)
        return;
    bool ok;
    // Stop the rings even when the device is gone, the pages get other uses.
    if (d->uas)
        ok = uas_recover(d);
    else {
        ok = usb_control(u, 0x21, 0xff, 0, 0, NULL, 0) >= 0;
        ok = usb_recover(u, d->in) && usb_recover(u, d->out) && ok;
        ok = ok && usb_control(u, 2, 1, 0, 0x80 | d->in / 2, NULL, 0) >= 0 &&
             usb_control(u, 2, 1, 0, d->out / 2, NULL, 0) >= 0;
    }
    d->phase = IDLE;
    if (ok && !d->retries++)
        begin(d);
    else
        complete(d, false);
}

// A device that stops answering must not hang its readers.
void disk_tick(void)
{
    for (struct store *d = disks; d < disks + DISKS; d++)
        if (d->usb && d->phase >= COMMAND && d->phase <= STATUS &&
            monotonic_ns() - d->started > 30000000000) {
            d->lost = true;
            store_broken(d);
        }
}

static unsigned char reply[PAGE_SIZE] __attribute__((aligned(PAGE_SIZE)));

static void rescue(struct store *d)
{
    if (!usb_connected(d->usb))
        d->usb->failed = true;
    if (d->usb->failed && d->phase >= COMMAND && d->phase <= STATUS)
        store_broken(d);
    while (d->phase == BROKEN)
        disk_work(d->usb);
}

// One transfer of a synchronous command. False after an error, which leaves
// the endpoint usable, and for a device that does not answer.
bool store_step(struct store *d, unsigned dci, const struct segment *s)
{
    struct usb_device *u = d->usb;
    u->polled = dci;
    if (!usb_transfer(u, dci, s, 1))
        return false;
    for (unsigned ms = 0; u->polled && ms < 2000; ms++)
        usb_delay(1);
    bool silent = u->polled;
    if (!silent && (u->code == CC_SUCCESS || u->code == CC_SHORT))
        return true;
    u->polled = 0;
    usb_recover(u, dci);
    usb_control(u, 2, 1, 0, (dci & 1) << 7 | dci / 2, NULL, 0);
    u->failed |= silent; // or many commands would add up to a lockup
    return false;
}

// Synchronous command during enumeration, through the event ring poll.
static bool scsi(struct store *d, const unsigned char *command, unsigned size, void *data,
                 unsigned length)
{
    memset(reply, 0, length);
    memcpy(wrap(d, length, true, size), command, size);
    if (d->uas) {
        bool ok = uas_scsi(d, reply, length);
        if (data)
            memcpy(data, reply, length);
        return ok;
    }
    struct segment step[] = {{physical(d->block), 31}, {physical(reply), length},
                             {physical(d->block), 13}};
    for (unsigned i = 0; i < 3; i++) {
        if (i == 1 && !length)
            continue;
        if (!store_step(d, i ? d->in : d->out, step + i) && (i != 1 || d->usb->failed))
            return false;
    }
    if (data)
        memcpy(data, reply, length);
    return !memcmp(d->block, "USBS", 4) && !d->block[12];
}

static const unsigned char *peek(struct store *d, uint64_t sector)
{
    unsigned char c[16] = {0x88};
    uint32_t blocks = PAGE_SIZE / d->sector;
    if (sector >= d->size / d->sector || blocks > d->size / d->sector - sector)
        return NULL;
    if (sector <= UINT32_MAX - blocks) { // READ(10) works everywhere
        c[0] = 0x28;
        put32(c + 2, sector);
        c[8] = blocks;
    } else {
        put32(c + 2, sector >> 32);
        put32(c + 6, sector);
        put32(c + 10, blocks);
    }
    return scsi(d, c, c[0] == 0x28 ? 10 : 16, NULL, PAGE_SIZE) ? reply : NULL;
}

static bool capacity(struct store *d, char *name)
{
    unsigned char inquiry[36], c[32] = {0};
    if (!scsi(d, (unsigned char[6]){0x12, [4] = 36}, 6, inquiry, 36) || (inquiry[0] & 31))
        return false;
    memcpy(name, inquiry + 8, 24);
    name[24] = 0;
    bool ready = false;
    for (unsigned i = 0; i < 20 && !ready; i++) {
        ready = scsi(d, (unsigned char[6]){0}, 6, NULL, 0);
        if (!ready) { // fetch the sense data, which also clears it
            scsi(d, (unsigned char[6]){3, [4] = 18}, 6, c, 18);
            usb_delay(i ? 50 : 0);
        }
    }
    if (!ready || !scsi(d, (unsigned char[10]){0x25}, 10, c, 8))
        return false;
    uint32_t v[3];
    memcpy(v, c, 8);
    uint64_t last = __builtin_bswap32(v[0]);
    d->sector = __builtin_bswap32(v[1]);
    if (last == UINT32_MAX) {
        if (!scsi(d, (unsigned char[16]){0x9e, 0x10, [13] = 32}, 16, c, 32))
            return false;
        memcpy(v, c, 12);
        last = (uint64_t)__builtin_bswap32(v[0]) << 32 | __builtin_bswap32(v[1]);
        d->sector = __builtin_bswap32(v[2]);
    }
    if (d->sector < 512 || d->sector > 4096 || (d->sector & (d->sector - 1)) || last >= 1UL << 48)
        return false;
    d->size = (last + 1) * d->sector;
    return true;
}

static bool disk_bind(struct usb_device *u, const unsigned char *in, const unsigned char *end)
{
    const unsigned char *uas = uas_find(in, end);
    if (!uas && (in[5] != 8 || in[6] != 6 || in[7] != 0x50))
        return false;
    struct store *d = disks;
    while (d < disks + DISKS && d->usb)
        d++;
    if (d == disks + DISKS)
        return false;
    static const char names[DISKS][4] = {"sda", "sdb", "sdc", "sdd"};
    unsigned generation = d->generation + 1;
    struct wait_queue wait = d->wait;
    memset(d, 0, sizeof *d);
    d->generation = generation;
    d->wait = wait;
    d->uas = uas && (u->speed < 4 || xhci_streams) && uas_pipes(d, uas, end);
    if (d->uas)
        in = uas;
    else if (in[7] != 0x50)
        return false;
    for (const unsigned char *e = in; !d->uas && (e = usb_find(e, end, 5));)
        if ((e[3] & 3) == 2)
            *(e[2] & 0x80 ? &d->in : &d->out) = usb_dci(e[2]);
    char model[25];
    static const struct store_port port = {.start = begin, .peek = peek, .rescue = rescue};
    d->port = &port;
    d->usb = u;
    u->data = d;
    u->streams = d->uas && u->speed >= 4;
    if (!d->in || !d->out || usb_control(u, 0, 9, u->configuration, 0, NULL, 0) < 0 ||
        (in[3] && usb_control(u, 1, 11, in[3], in[2], NULL, 0) < 0) || // alternate setting
        !usb_endpoints(u, in, end, 0) || !capacity(d, model))
        goto fail;
    const char *name = names[d - disks];
    d->phase = IDLE;
    d->live = true;
    struct store_part *whole = d->parts = parts[d - disks];
    for (unsigned i = 0; i < PARTS; i++)
        whole[i].info.size = 0;
    memcpy(whole->name, name, 4);
    whole->store = d;
    whole->info = (struct sys_block){whole->name, "usb", .major = 8, .minor = (d - disks) * 16,
                                     .sector = d->sector, .removable = true, .size = d->size};
    parts_find(d);
    if (u->failed)
        goto fail;
    if (!volume_attach(d) && !raw_attach(d))
        goto fail;
    parts_show(d);
    klog(KERN_INFO, "usb: %s %s size=%lu bytes%s", name, model, d->size, d->uas ? " UAS" : "");
    return true;
fail:
    d->live = false;
    d->usb = NULL;
    return false;
}

static void disk_unbind(struct usb_device *u)
{
    struct store *d = u->data;
    d->live = false;
    d->usb = NULL;
    d->stuck = u->stuck;
    d->user->detach(d);
    parts_hide(d);
}

const struct usb_class usb_disk = {disk_bind, disk_done, disk_work, disk_unbind};
