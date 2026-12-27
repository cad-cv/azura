// Group descriptors of ext4. group_blocks and group_inodes make up the bitmaps
// of groups that mkfs or resize2fs only marked as unused, which spares huge
// volumes from writing all of them.
#include "journal.h"

enum { INODES_BLANK = 1, BLOCKS_BLANK = 2 };

unsigned desc_size;
static unsigned reserved_gdt, first_meta; // blocks kept for growth, first descriptor block of meta_bg
static bool summed, sparse, pair, meta; // pair: only these two groups have copies of the superblock
static unsigned copies[2];
static byte uuid[16];

void group_setup(const byte *s)
{
    unsigned ro = word(s + 100), incompat = word(s + 96);
    desc_size = incompat & 128 ? half(s + 254) : 32;
    summed = ro & 0x10;
    sparse = ro & 1;
    pair = word(s + 92) & 0x200;
    copies[0] = word(s + 588);
    copies[1] = word(s + 592);
    meta = incompat & 16;
    first_meta = word(s + 260);
    reserved_gdt = half(s + 206);
    memcpy(uuid, s + 104, 16);
}

// One bit for each group known to have no free blocks, then the same for inodes.
static uint64_t *full;
static size_t full_words; // of one kind

static size_t full_pages(void)
{
    return (full_words * 16 + PAGE_SIZE - 1) / PAGE_SIZE;
}

// A small volume is searched quickly without it, and so is any without memory.
void group_open(void)
{
    group_close();
    size_t groups = (blocks - 1) / bpg + 1;
    if (groups < 1024)
        return;
    full_words = groups / 64 + 1;
    uintptr_t pa = alloc_pages(full_pages());
    if (pa)
        full = memset(direct(pa), 0, full_pages() * PAGE_SIZE);
}

void group_close(void)
{
    if (full)
        free_pages(physical(full), full_pages());
    full = NULL;
}

void group_full(bool ino, unsigned group, bool yes)
{
    if (!full)
        return;
    uint64_t *word = &full[(ino ? full_words : 0) + group / 64], bit = 1UL << (group % 64);
    if (!(*word & bit) == !yes)
        return;
    if (yes) // sharers of the kernel lock come here for groups side by side
        __atomic_fetch_or(word, bit, __ATOMIC_RELAXED);
    else
        __atomic_fetch_and(word, ~bit, __ATOMIC_RELAXED);
}

// First group from here on that may have something free, or stop.
unsigned group_next(bool ino, unsigned group, unsigned stop)
{
    while (full && group < stop) {
        uint64_t open = ~full[(ino ? full_words : 0) + group / 64] >> (group % 64);
        if (open)
            return group + __builtin_ctzl(open) < stop ? group + __builtin_ctzl(open) : stop;
        group = (group | 63) + 1;
    }
    return group < stop ? group : stop;
}

static unsigned per_block(void)
{
    return PAGE_SIZE / desc_size;
}

static bool has_super(unsigned group)
{
    if (pair)
        return !group || group == copies[0] || group == copies[1];
    if (!sparse || group < 2)
        return true;
    for (unsigned base = 3; base < 8; base += 2) {
        size_t n = base;
        while (n < group)
            n *= base;
        if (n == group)
            return true;
    }
    return false;
}

static bool in_meta(unsigned group)
{
    return meta && group / per_block() >= first_meta;
}

size_t group_home(unsigned group, unsigned *offset)
{
    unsigned index = group / per_block(), first = index * per_block();
    *offset = group % per_block() * desc_size;
    return in_meta(group) ? (size_t)first * bpg + has_super(first) : 1 + index;
}

byte *group_hold(unsigned group)
{
    unsigned offset;
    size_t block = group_home(group, &offset);
    byte *page = block < blocks ? block_hold(block, false) : NULL;
    return page ? page + offset : NULL;
}

size_t group_place(const byte *desc, enum place what)
{
    return word(desc + what) | (desc_size >= 64 ? (size_t)word(desc + 32 + what) << 32 : 0);
}

unsigned group_count(const byte *desc, enum tally what)
{
    return half(desc + what) | (desc_size >= 64 ? half(desc + 32 + what) << 16 : 0);
}

void group_set(byte *desc, enum tally what, unsigned n)
{
    put16(desc + what, n);
    if (desc_size >= 64)
        put16(desc + 32 + what, n >> 16);
}

static unsigned crc16(unsigned sum, const void *data, unsigned len)
{
    for (const byte *p = data; len--; p++) {
        sum ^= *p;
        for (unsigned i = 0; i < 8; i++)
            sum = sum & 1 ? sum >> 1 ^ 0xa001 : sum >> 1;
    }
    return sum;
}

void group_seal(byte *desc, unsigned group)
{
    if (!summed)
        return;
    unsigned sum = crc16(crc16(0xffff, uuid, 16), &group, 4);
    sum = crc16(sum, desc, 30);
    if (desc_size > 32)
        sum = crc16(sum, desc + 32, desc_size - 32);
    put16(desc + 30, sum);
}

void group_done(byte *desc, unsigned group, bool changed)
{
    if (changed)
        group_seal(desc, group);
    block_done(desc, changed);
}

static void mark(byte *map, size_t from, size_t to)
{
    for (; from < to; from++)
        map[from / 8] |= 1u << (from % 8);
}

// True if they changed something. The blocks that a group uses before anything is allocated: copies of the
// superblock and the descriptors, and its own bitmaps and inodes if they are here.
bool group_blocks(byte *map, byte *desc, unsigned group, unsigned limit)
{
    unsigned flags = half(desc + 18);
    if (!summed || !(flags & BLOCKS_BLANK))
        return false;
    size_t first = (size_t)group * bpg, used = has_super(group);
    unsigned total = (blocks - 1) / bpg + 1, at = group % per_block();
    if (in_meta(group))
        used += at < 2 || at == per_block() - 1;
    else if (used)
        used += (meta ? first_meta : (total - 1) / per_block() + 1) + reserved_gdt;
    memset(map, 0, PAGE_SIZE);
    mark(map, 0, used < limit ? used : limit);
    for (unsigned i = 0; i < 3; i++) {
        size_t block = group_place(desc, (enum place[]){BLOCK_MAP, INODE_MAP, INODE_TABLE}[i]);
        size_t end = block + (i == 2 ? (per_group * inode_size + PAGE_SIZE - 1) / PAGE_SIZE : 1);
        for (; block < end; block++)
            if (block >= first && block - first < limit)
                mark(map, block - first, block - first + 1);
    }
    mark(map, limit, PAGE_SIZE * 8);
    put16(desc + 18, flags & ~BLOCKS_BLANK);
    return true;
}

bool group_inodes(byte *map, byte *desc)
{
    unsigned flags = half(desc + 18);
    if (!summed || !(flags & INODES_BLANK))
        return false;
    memset(map, 0, PAGE_SIZE);
    mark(map, per_group, PAGE_SIZE * 8);
    group_set(desc, UNUSED, per_group);
    put16(desc + 18, flags & ~INODES_BLANK);
    return true;
}

// Inodes from here on were never used. e2fsck does not read them, so they may
// hold anything and have to be taken in order.
unsigned group_touched(const byte *desc)
{
    unsigned unused = summed ? group_count(desc, UNUSED) : 0;
    return unused < per_group ? per_group - unused : 0;
}

void group_touch(byte *desc, unsigned index)
{
    if (summed && index >= group_touched(desc))
        group_set(desc, UNUSED, per_group - index - 1);
}
