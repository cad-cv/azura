// USB attached SCSI. The same disks as usb_disk.c, but command, status and both
// data directions have their own endpoint. One command at a time, with tag and
// stream 1. Without streams (USB 2) the device announces when data may move.
#include "usb_disk.h"

enum { IU_COMMAND = 1, IU_SENSE = 3, IU_READ_READY = 6, IU_WRITE_READY };

// The interface or one of its alternate settings that speaks UAS, or NULL.
const unsigned char *uas_find(const unsigned char *in, const unsigned char *end)
{
    unsigned number = in[2];
    for (const unsigned char *at = in; at + 9 <= end && at[0] >= 2; at += at[0])
        if (at[1] == 4) {
            if (at[2] != number)
                break;
            if (at[5] == 8 && at[6] == 6 && at[7] == 0x62)
                return at;
        }
    return NULL;
}

// Pipe usage descriptors follow the endpoints and name their purpose.
bool uas_pipes(struct store *d, const unsigned char *in, const unsigned char *end)
{
    unsigned pipe[5] = {0}, dci = 0;
    for (const unsigned char *at = in + in[0]; at + 4 <= end && at[0] >= 2 && at[1] != 4; at += at[0])
        if (at[1] == 5)
            dci = usb_dci(at[2]);
        else if (at[1] == 0x24 && at[2] >= 1 && at[2] <= 4)
            pipe[at[2]] = dci;
    d->command = pipe[1];
    d->status = pipe[2];
    d->in = pipe[3];
    d->out = pipe[4];
    return d->command && d->status && d->in && d->out;
}

unsigned char *uas_wrap(struct store *d)
{
    memset(d->block, 0, 32);
    d->block[0] = IU_COMMAND;
    d->block[3] = 1; // tag, big-endian
    return d->block + 16;
}

static bool listen(struct store *d)
{
    return usb_transfer(d->usb, d->status, &(struct segment){physical(d->sense), sizeof d->sense}, 1);
}

static bool move(struct store *d)
{
    d->moving = true;
    return usb_transfer(d->usb, d->op == SCSI_READ ? d->in : d->out, d->data, d->segments);
}

static void lose(struct store *d)
{
    d->lost = true;
    store_broken(d);
}

void uas_done(struct store *d, unsigned dci, unsigned code, unsigned left)
{
    bool ok = code == CC_SUCCESS || code == CC_SHORT;
    if (dci == d->command) {
        d->phase = DATA;
        if (!ok || (d->usb->streams && d->segments && !move(d)) || !listen(d))
            lose(d);
        return;
    }
    if (dci != d->status) {
        if (!d->moving)
            return;
        d->moving = false;
        d->halted = !ok;
        d->cut = !ok || left;
        if (d->phase == STATUS) // which came first
            d->halted ? store_broken(d) : store_end(d, !d->sense[6] && !d->cut);
        else if (!d->usb->streams && !listen(d))
            lose(d);
        return;
    }
    if (ok && (d->sense[0] == IU_READ_READY || d->sense[0] == IU_WRITE_READY) &&
        !d->usb->streams && !d->moving && d->segments) {
        if (!move(d))
            lose(d);
        return;
    }
    if (!ok || d->sense[0] != IU_SENSE || d->sense[3] != 1) {
        lose(d);
        return;
    }
    d->phase = STATUS;
    if (d->moving && !d->sense[6])
        return; // the data event is still to come
    if (d->moving || d->halted)
        store_broken(d);
    else
        store_end(d, !d->sense[6] && !d->cut);
}

// After an error with a status only the data endpoint needs a restart. Without
// one the device still owns the tag, so give it up.
bool uas_recover(struct store *d)
{
    struct usb_device *u = d->usb;
    unsigned dci = d->op == SCSI_READ ? d->in : d->out;
    bool ok = usb_recover(u, dci) && !d->lost;
    if (ok)
        return usb_control(u, 2, 1, 0, (dci & 1) << 7 | dci / 2, NULL, 0) >= 0;
    usb_recover(u, d->command);
    usb_recover(u, d->status);
    u->failed = true;
    return false;
}

// One command while enumerating. store_step waits for each transfer.
bool uas_scsi(struct store *d, void *data, unsigned length)
{
    struct segment command = {physical(d->block), 32}, status = {physical(d->sense), sizeof d->sense};
    bool moved = true;
    memset(d->sense, 0, sizeof d->sense);
    if (!store_step(d, d->command, &command))
        return false;
    if (length && !d->usb->streams) {
        if (!store_step(d, d->status, &status))
            return false;
        if (d->sense[0] == IU_SENSE)
            return false; // refused, there will be no data
    }
    if (length)
        moved = store_step(d, d->in, &(struct segment){physical(data), length});
    if (d->usb->failed || !store_step(d, d->status, &status))
        return false;
    return moved && d->sense[0] == IU_SENSE && !d->sense[6];
}
