// A disk that is not virtio-blk. store_raw.c serves its nodes from chunks,
// store_part.c finds partitions and store_volume.c lets one carry the ext4
// volume. usb_disk.c and nvme_disk.c carry out the commands.
#pragma once
#include "xhci.h"

#define CHUNKS 32
#define CHUNK 32768UL
#define BUNCH 30 // pages of one command
enum scsi_op { SCSI_READ, SCSI_WRITE, SCSI_FLUSH };
struct chunk {
    size_t index;
    uint64_t used, since; // last access, oldest change that is not on the device
    uintptr_t pa;
    bool valid, reading, writing, dirty, failed;
};
struct swap_job { // pages that go past the chunks
    size_t at;
    uintptr_t pages[BUNCH];
    unsigned op, count; // count is zero in a free one
    uint64_t order;
    void (*done)(void *, bool);
    void *arg;
};
#define SWAP_JOBS 8
struct store;
#define PARTS 16 // the whole disk comes first
struct store_part {
    struct cdev cdev; // first, so that a node finds its partition
    struct sys_block info; // start and size, zero in a free entry
    struct store *store;
    char name[16], uuid[40]; // that of a GPT
};
struct store_user {
    bool (*pick)(struct store *);          // fill in the next command, if any
    void (*finished)(struct store *, bool ok);
    void (*detach)(struct store *);
};
// The way to a kind of disks. peek reads 4 KiB while no command is in progress,
// and the result lasts until the next one.
struct store_port {
    void (*start)(struct store *); // the command that pick has filled in
    const unsigned char *(*peek)(struct store *, uint64_t sector);
    void (*rescue)(struct store *); // finish what a failed device left, or NULL
    const struct disk_lower *lower; // the volume needs no pick, or NULL
};
struct store {
    const struct store_port *port;
    bool live, busy; // still there, has a command in progress
    struct usb_device *usb; // these are for usb_disk.c
    const struct store_user *user;
    struct store_part *parts; // stays valid for files that outlast the disk
    unsigned in, out, generation, sector, retries;
    size_t size;
    bool cut, stuck; // short data, memory the controller did not let go of
    // usb_uas.c: data under way or stopped by an error, a command without answer
    bool uas, moving, halted, lost;
    unsigned command, status; // its other endpoints
    unsigned char sense[112];
    uint64_t started;
    enum { IDLE, COMMAND, DATA, STATUS, BROKEN } phase;
    void *disk; // of nvme_disk.c
    // The command in progress.
    enum scsi_op op;
    size_t at;
    struct segment data[BUNCH];
    unsigned segments;
    uint32_t tag;
    unsigned char block[64]; // command, then status
    // store_raw.c
    struct chunk *job;
    struct swap_job swaps[SWAP_JOBS], *swapping;
    uint64_t clock, flushes, flushing, wanted;
    bool flush_failed, write_failed;
    struct chunk chunks[CHUNKS];
    struct wait_queue wait;
};
void store_next(struct store *);
void store_done(struct store *, bool ok); // the command, and go on
void parts_find(struct store *);
int part_grow(struct store *, int number, long start, long size); // in bytes
void parts_show(struct store *); // in /sys
void parts_hide(struct store *);
bool raw_attach(struct store *); // both create the nodes
bool volume_attach(struct store *);
void volume_grown(void); // its partition did
const struct store_part *volume_part(void); // that has the volume
