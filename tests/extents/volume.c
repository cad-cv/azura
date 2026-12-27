// Block cache and journal stand-ins for the extent tree test. Pages come from
// an image file. block_hold is a place where the kernel may sleep, so it calls
// on_sleep. Discarded blocks get poisoned, a changed page must be logged.
#include "volume.h"

int open(const char *, int, ...);
long pread(int, void *, size_t, long), pwrite(int, const void *, size_t, long);
int posix_memalign(void **, size_t, size_t);
int close(int);

struct page {
    size_t block;
    struct page *next, *owner; // by block, by address
    unsigned holds;
    bool logged, touched;
    byte *data, *copy; // copy: as last logged
};

#define BUCKETS 65536
static struct page *by_block[BUCKETS], *by_data[BUCKETS], **touched;
static size_t touches, room;
static int fd;
struct journal journal;
bool ext_writable = true;
struct ext_spare ext_spare;
size_t blocks, step, holds, disk_blocks;
unsigned inodes, per_group, inode_size, bpg, held_pages, budget;
static unsigned spent;
static size_t waiting, revokes; // revokes: blocks that are not free yet
static uint64_t **held, **revoked; // freed and revoked blocks per group
bool all_logged;
void (*on_sleep)(void);

static unsigned slot(size_t n)
{
    return n * 0x9e3779b97f4a7c15ull >> 48;
}

static uint64_t *bits(uint64_t **maps, size_t block)
{
    uint64_t **map = &maps[block / bpg];
    if (!*map)
        *map = calloc(1, PAGE_SIZE);
    return &(*map)[block % bpg / 64];
}

static struct page *find(size_t block)
{
    struct page *p = by_block[slot(block)];
    while (p && p->block != block)
        p = p->next;
    return p;
}

static struct page *owner(const byte *data)
{
    size_t base = (size_t)data / PAGE_SIZE;
    struct page *p = by_data[slot(base)];
    while (p && (size_t)p->data / PAGE_SIZE != base)
        p = p->owner;
    CHECK(p, "%p is no page", (const void *)data);
    return p;
}

static struct page *get(size_t block)
{
    CHECK(block < blocks, "block %lu", block);
    struct page *p = find(block);
    if (p)
        return p;
    p = calloc(1, sizeof *p);
    p->block = block;
    if (posix_memalign((void **)&p->data, PAGE_SIZE, PAGE_SIZE) ||
        posix_memalign((void **)&p->copy, PAGE_SIZE, PAGE_SIZE))
        abort();
    if (pread(fd, p->data, PAGE_SIZE, block * PAGE_SIZE) != PAGE_SIZE)
        abort();
    memcpy(p->copy, p->data, PAGE_SIZE);
    p->next = by_block[slot(block)];
    by_block[slot(block)] = p;
    unsigned at = slot((size_t)p->data / PAGE_SIZE);
    p->owner = by_data[at];
    by_data[at] = p;
    return p;
}

const byte *peek(size_t block)
{
    return get(block)->data;
}

byte *block_hold(size_t block, bool blank)
{
    holds++;
    if (on_sleep)
        on_sleep();
    struct page *p = get(block);
    if (!p->touched) {
        if (touches == room)
            touched = realloc(touched, (room = room * 2 + 64) * sizeof *touched);
        p->touched = true;
        touched[touches++] = p;
    }
    p->holds++;
    held_pages++;
    if (blank) {
        memset(p->data, 0, PAGE_SIZE);
        memset(p->copy, 0xff, PAGE_SIZE); // has to be logged
    }
    return p->data;
}

static struct page *put(byte *data)
{
    struct page *p = owner(data);
    CHECK(p->holds, "block %lu", p->block);
    p->holds--;
    held_pages--;
    return p;
}

void block_put(byte *data, bool dirty)
{
    CHECK(!dirty, "metadata put as file data");
    put(data);
}

void block_log(byte *data)
{
    struct page *p = put(data);
    memcpy(p->copy, p->data, PAGE_SIZE);
    p->logged = true;
    spent++;
}

static void drop(struct page *p)
{
    CHECK(!p->holds, "block %lu is freed while held", p->block);
    memset(p->data, 0xdb, PAGE_SIZE);
    memset(p->copy, 0xdb, PAGE_SIZE);
}

void cache_discard(size_t start, size_t count)
{
    if (count > 512) {
        for (unsigned i = 0; i < BUCKETS; i++)
            for (struct page *p = by_block[i]; p; p = p->next)
                if (p->block - start < count)
                    drop(p);
    } else
        for (size_t i = start; i < start + count; i++)
            if (find(i))
                drop(find(i));
}

void journal_revoke(size_t block)
{
    CHECK(taken(block), "block %lu is revoked, but free", block);
    uint64_t *word = bits(revoked, block), bit = 1ul << (block % bpg % 64);
    CHECK(!(*word & bit), "block %lu is revoked twice", block);
    *word |= bit;
    revokes++;
}

void journal_freed(size_t start, size_t count)
{
    // A node was logged. Only its revoke record keeps recovery off the block.
    for (size_t i = start; i < start + count; i++) {
        struct page *p = find(i);
        uint64_t *word = bits(revoked, i), *wait = bits(held, i), bit = 1ul << (i % bpg % 64);
        CHECK(*word & bit || !(all_logged || (p && p->logged)), "node %lu was freed without a revoke", i);
        revokes -= !!(*word & bit);
        *word &= ~bit;
        if (p)
            p->logged = false;
        CHECK(!(*wait & bit), "block %lu is freed twice", i);
        *wait |= bit;
    }
    waiting += count;
}

uint64_t journal_held(size_t bit)
{
    CHECK(bit % bpg % 64 == 0, "bit %lu", bit);
    const uint64_t *map = held[bit / bpg];
    return map ? map[bit % bpg / 64] : 0;
}

// Direct map addresses made of pointers, only for group_open.
uintptr_t alloc_pages(size_t count)
{
    void *p = NULL;
    return posix_memalign(&p, PAGE_SIZE, count * PAGE_SIZE) ? 0 : physical(p);
}

bool free_pages(uintptr_t pa, size_t count)
{
    free(direct(pa));
    return !!count;
}

int journal_start(void)
{
    return 0;
}

bool journal_stop(int err, bool *again)
{
    return (void)err, (void)again, false;
}

bool journal_spent(void)
{
    return spent > budget;
}

void volume_commit(void)
{
    spent = 0;
    for (size_t i = 0; waiting && i <= (blocks - 1) / bpg; i++) {
        free(held[i]);
        held[i] = NULL;
    }
    waiting = 0;
}

size_t volume_waiting(void)
{
    return waiting;
}

bool taken(size_t block)
{
    byte *desc = NULL;
    void (*saved)(void) = on_sleep;
    on_sleep = NULL;
    desc = group_hold(block / bpg);
    size_t map = group_place(desc, BLOCK_MAP);
    bool blank = half(desc + 18) & 2;
    block_put(desc, false);
    on_sleep = saved;
    return !blank && peek(map)[block % bpg / 8] >> (block % bpg % 8) & 1;
}

void volume_quiet(void)
{
    CHECK(!held_pages, "%u pages are still held", held_pages);
    CHECK(!revokes, "%lu revoked blocks were not freed", revokes);
    while (touches) {
        struct page *p = touched[--touches];
        p->touched = false;
        CHECK(!memcmp(p->data, p->copy, PAGE_SIZE), "block %lu changed but was not logged", p->block);
    }
}

static size_t zeros(size_t map, unsigned limit)
{
    const byte *p = peek(map);
    size_t n = 0;
    for (unsigned i = 0; i < limit; i++)
        n += !(p[i / 8] >> (i % 8) & 1);
    for (unsigned i = limit; i < PAGE_SIZE * 8; i++)
        CHECK(p[i / 8] >> (i % 8) & 1, "bit %u behind the group in bitmap %lu", i, map);
    return n;
}

// Groups without cached bitmaps did not change.
size_t volume_audit(void)
{
    void (*saved)(void) = on_sleep;
    on_sleep = NULL;
    size_t total = 0, itotal = 0, checked = 0;
    for (size_t group = 0; group <= (blocks - 1) / bpg; group++) {
        byte *desc = group_hold(group);
        size_t map = group_place(desc, BLOCK_MAP), imap = group_place(desc, INODE_MAP);
        unsigned count = group_count(desc, FREE_BLOCKS), icount = group_count(desc, FREE_INODES),
                 flags = half(desc + 18);
        size_t left = blocks - group * bpg;
        if (!(flags & 2) && find(map)) {
            size_t n = zeros(map, left < bpg ? left : bpg);
            CHECK(n == count, "group %lu has %lu free blocks, says %u", group, n, count);
            checked++;
        }
        if (!(flags & 1) && find(imap)) {
            size_t n = zeros(imap, per_group);
            CHECK(n == icount, "group %lu has %lu free inodes, says %u", group, n, icount);
        }
        total += count;
        itotal += icount;
        block_put(desc, false);
    }
    CHECK(total == free_blocks && itotal == free_inodes, "sums %lu/%lu, totals %lu/%u", total, itotal, free_blocks,
          free_inodes);
    const byte *s = peek(0) + 1024;
    size_t stored = word(s + 12) | (desc_size >= 64 ? (size_t)word(s + 344) << 32 : 0);
    CHECK(stored == free_blocks && word(s + 16) == free_inodes, "superblock says %lu", stored);
    on_sleep = saved;
    return checked;
}

void volume_open(const char *image)
{
    static byte s[1024];
    fd = open(image, 2);
    if (fd < 0 || pread(fd, s, 1024, 1024) != 1024)
        abort();
    // As super() in kernel/ext4.c does it.
    size_t high = word(s + 96) & 128 ? ~0ul : 0;
    blocks = disk_blocks = word(s + 4) | ((size_t)word(s + 336) << 32 & high);
    free_blocks = word(s + 12) | ((size_t)word(s + 344) << 32 & high);
    bpg = word(s + 32);
    inodes = word(s);
    free_inodes = word(s + 16);
    per_group = word(s + 40);
    inode_size = half(s + 88);
    held = calloc((blocks - 1) / bpg + 1, sizeof *held);
    revoked = calloc((blocks - 1) / bpg + 1, sizeof *revoked);
    group_setup(s);
    group_open();
}

void volume_close(void)
{
    volume_quiet();
    for (unsigned i = 0; i < BUCKETS; i++)
        for (struct page *p = by_block[i], *next; p; p = next) {
            if (p->logged && pwrite(fd, p->data, PAGE_SIZE, p->block * PAGE_SIZE) != PAGE_SIZE)
                abort();
            next = p->next;
            free(p->data);
            free(p->copy);
            free(p);
        }
    volume_commit();
    free(touched);
    group_close();
    free(held);
    for (size_t i = 0; i <= (blocks - 1) / bpg; i++)
        free(revoked[i]);
    free(revoked);
    close(fd);
}
