// What a CPU did as a sharer of the kernel lock and has not added to the
// common state yet. Nobody else looks at it: other sharers leave what they find
// here to the ordinary path, and cpu_lock folds it in before any exclusive
// holder can run. So a transaction commits only complete bitmaps and counts.
#pragma once
#include "cache.h"

#define LOT_SPARES 32 // empty slots of the cache with a frame
#define LOT_FRESH 64 // new dirty blocks in no queue yet
#define LOT_RUNS 16 // deleted blocks
#define LOT_INODES 16 // deleted inodes
#define LOT_NAMES 64 // new inodes, not in the table of ext4_names.c yet

struct lot {
    bool used;
    unsigned spares, fresh_count, runs, inode_count, name_count;
    struct buffer *spare[LOT_SPARES], *fresh[LOT_FRESH];
    // Blocks of the volume that are taken in the bitmap, for the next files.
    size_t start;
    unsigned left, last, home, committed; // last: size of the last window, home: group plus one

    struct {
        size_t start;
        unsigned len;
    } run[LOT_RUNS];

    unsigned gone; // blocks in run
    unsigned inode[LOT_INODES];
    struct ext_inode *name[LOT_NAMES];
    struct mount *mnt; // changes of its count
    int mounts, writers;
} __attribute__((aligned(128)));

struct lot *lot_own(void); // that of this CPU, for a change
struct lot *lot_look(void);
void lot_name(struct ext_inode *); // ext_enter
bool lot_mine(struct ext_inode *); // ext_leave can do it
void lot_forget(struct ext_inode *);
void ext_fold(struct lot *); // blocks and inodes, see ext4_share.c
