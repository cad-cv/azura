// ext4 under a share of the kernel lock. Every function that says no has
// changed nothing, and what it was asked about stays as it is while the caller
// holds the locks of the inodes. Then the change itself cannot fail.
#pragma once
#include "journal.h"

#define SHARE_PAGES 17 // most of one write, 64 KiB anywhere
bool ext_write_shared(struct inode *, struct space *, uintptr_t from, size_t len,
                      size_t pos); // the caller has probed from

bool ext_create_shared(struct inode *dir, struct inode *, struct ext_inode *, const char *name);
bool ext_remove_shared(struct inode *dir, struct inode *, const char *name); // nobody else can reach it any more

struct buffer *ext_row(unsigned ino, byte **raw); // the block with this inode, NULL if it may not change now
unsigned ext_take_blocks(struct inode *, size_t goal, unsigned want, size_t *start); // 0: no. goal 0: a new file
void ext_untake_blocks(size_t start, unsigned count); // right after ext_take_blocks
bool ext_freeable_blocks(size_t start, size_t count);
void ext_free_blocks(size_t start, size_t count);
unsigned ext_take_inode(unsigned near, struct buffer **row, byte **raw); // 0: no
bool ext_freeable_inode(unsigned ino);
void ext_free_inode(unsigned ino);
bool ext_enter_room(void);
bool extent_fast(struct inode *, unsigned logical, struct extent *);
void ext_newborn(byte *raw, struct inode *);
void ext_record(byte *p, unsigned rec, const char *name, struct inode *);
