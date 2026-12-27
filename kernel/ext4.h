// Shared disk layout for the single mounted ext4 filesystem.
// Bitmap operations use global block numbers and one-based inode numbers.
#pragma once
#include <kernel/disk.h>
typedef unsigned char byte;

struct ext_inode {
    struct inode *node;
    struct ext_inode *next; // deleted, see ext4_orphan.c
    // Kept by kernel/ext4_names.c: the inode table, and directories in memory.
    struct ext_inode *peer, *after, **back;
    struct dentry *entry; // set while all its names are there
    bool hot;
    byte root[60];
    size_t sectors;
    unsigned flags, expected, window; // next block in order, readahead
    bool fast, deleted;
    unsigned lot; // place in the list of a CPU, not in the table yet, see lot.h
    long born[2]; // creation time, zero if not recorded
};

// Where one logical block lives. A hole has no block and counts one page.
struct extent {
    size_t block;
    unsigned before, run; // blocks of the same extent on either side, run includes this
};

int ext_find(struct inode *, unsigned logical, struct extent *, struct task *, bool park);
bool extent_fast(struct inode *, unsigned logical, struct extent *); // of resident nodes, for sharers
extern struct inode *ext_busy; // its blocks or size are changing
extern size_t blocks;
extern unsigned inodes, per_group, inode_size, bpg, desc_size;

// What is free. Sharers count here with atomic operations and leave the
// superblock to ext_counts, which runs before a transaction commits.
extern struct ext_spare {
    size_t blocks;
    unsigned inodes;
} __attribute__((aligned(64))) ext_spare;

void ext_counts(byte *super);
void ext_image(byte *raw, struct inode *);

// One run of bits in a bitmap, see ext4_alloc.c. desc and map are resident.
struct slice {
    bool ino, take, fresh; // fresh: the bitmap was made up just now, log both
    unsigned group, at, len, free;
    byte *desc, *map;
};

int slice_find(struct slice *, unsigned from, unsigned want);
void slice_apply(struct slice *, bool dir);

static inline unsigned word(const byte *p)
{
    uint32_t n;
    memcpy(&n, p, 4);
    return n;
}

static inline unsigned half(const byte *p)
{
    return p[0] | p[1] << 8;
}

static inline void put16(byte *p, unsigned n)
{
    p[0] = n;
    p[1] = n >> 8;
}

static inline void put32(byte *p, unsigned n)
{
    memcpy(p, &n, 4);
}

// Block numbers have 48 bits, the upper ones in some other place.
static inline size_t leaf_start(const byte *e)
{
    return word(e + 8) | (size_t)half(e + 6) << 32;
}

static inline size_t index_child(const byte *e)
{
    return word(e + 4) | (size_t)half(e + 8) << 32;
}

static inline void put_start(byte *e, size_t block)
{
    put32(e + 8, block);
    put16(e + 6, block >> 32);
}

static inline void put_child(byte *e, size_t block)
{
    put32(e + 4, block);
    put16(e + 8, block >> 32);
}

// Fields of a group descriptor.
enum place { BLOCK_MAP = 0, INODE_MAP = 4, INODE_TABLE = 8 };

enum tally { FREE_BLOCKS = 12, FREE_INODES = 14, USED_DIRS = 16, UNUSED = 28 };

void group_setup(const byte *super);
void group_open(void);
void group_close(void);
void group_full(bool ino, unsigned group, bool yes);
unsigned group_next(bool ino, unsigned group, unsigned stop);
byte *group_hold(unsigned group);
size_t group_home(unsigned group, unsigned *offset); // where its descriptor is
void group_seal(byte *desc, unsigned group); // checksum
void group_done(byte *desc, unsigned group, bool changed);
size_t group_place(const byte *desc, enum place);
unsigned group_count(const byte *desc, enum tally);
void group_set(byte *desc, enum tally, unsigned);
bool group_blocks(byte *map, byte *desc, unsigned group, unsigned limit);
bool group_inodes(byte *map, byte *desc);
unsigned group_touched(const byte *desc);
void group_touch(byte *desc, unsigned index);
byte *block_hold(size_t block, bool blank);
void block_put(byte *, bool dirty); // dirty file data
void block_log(byte *); // changed metadata

static inline void block_done(byte *p, bool changed)
{
    if (changed)
        block_log(p);
    else
        block_put(p, false);
}

int ext_take(bool inode, bool dir, size_t goal, size_t *start, unsigned *count);
int ext_free(bool inode, bool dir, size_t start, size_t count);
int ext_free_meta(size_t block); // a block that was logged
int ext_inode(struct inode *, unsigned ino); // read it from disk
void ext_drop(struct inode *); // forget what ext_inode added
struct inode *ext_known(unsigned ino);
void ext_enter(struct ext_inode *); // make a new inode known
void ext_leave(struct ext_inode *);
void ext_loaded(struct dentry *);
int ext_adopt(void);
int ext_orphan(struct inode *); // the last link is gone
int ext_store(struct inode *); // ext_save inside an operation
int ext_truncate(struct inode *, size_t);
int ext_append(struct inode *, size_t first, unsigned count);
int ext_edit(struct inode *, size_t *first, size_t last, bool reserve);
int ext_mapped(struct inode *, size_t first, size_t last, size_t *count);
int ext_attrs_free(unsigned ino);
int ext_attrs_load(struct inode *, const byte *raw);
int ext_attrs_create(struct inode *);
byte *ext_raw(unsigned);
int ext_page(struct inode *, unsigned, byte **);
int ext_trim(struct inode *, size_t keep);
int ext_carve(struct inode *, size_t first, size_t *last, bool unwritten);
int ext_shorten(struct inode *, size_t keep); // ext_trim in more than one transaction
int ext_mark(struct inode *); // have ext_adopt call ext_shorten after a crash
