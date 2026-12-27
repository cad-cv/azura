// One USB disk. usb_disk.c runs SCSI commands by the bulk-only transport and
// usb_uas.c by USB Attached SCSI. store.h has what all kinds of disks share.
#pragma once
#include "store.h"

void store_broken(struct store *); // needs a reset, which waits for the scheduler
void store_end(struct store *, bool ok); // the command, perhaps for a second try
bool store_step(struct store *, unsigned dci, const struct segment *); // polled transfer
const unsigned char *uas_find(const unsigned char *interface, const unsigned char *end);
bool uas_pipes(struct store *, const unsigned char *interface, const unsigned char *end);
unsigned char *uas_wrap(struct store *);
void uas_done(struct store *, unsigned dci, unsigned code, unsigned left);
bool uas_recover(struct store *);
bool uas_scsi(struct store *, void *data, unsigned length);
