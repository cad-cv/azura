// Partitions of a disk, from a DOS table or a GPT. parts_find fills in
// d->parts while the disk is enumerated, part_grow makes a partition longer.
// Logical partitions are not supported.
#include "store.h"
#include <kernel/sysdev.h>
#include <kernel/boot.h>

static uint64_t le(const unsigned char *p, unsigned size)
{
    uint64_t v = 0;
    while (size--)
        v = v << 8 | p[size];
    return v;
}

static void add(struct store *d, unsigned number, uint64_t start, uint64_t count)
{
    uint64_t total = d->size / d->sector;
    if (number >= PARTS || !start || !count || start >= total || count > total - start)
        return;
    struct store_part *p = &d->parts[number];
    p->name[0] = p->uuid[0] = 0;
    text_add(p->name, sizeof p->name, d->parts->name);
    if (p->name[length(p->name) - 1] <= '9') // nvme0n1p1
        text_add(p->name, sizeof p->name, "p");
    text_number(p->name, sizeof p->name, number);
    p->store = d;
    p->info = d->parts->info;
    p->info.name = p->name;
    p->info.parent = &d->parts->info;
    p->info.minor += number;
    p->info.start = start * d->sector;
    p->info.size = count * d->sector;
}

// Three little-endian numbers, then bytes.
static void uuid(char *out, const unsigned char *p)
{
    static const unsigned char order[] = {3, 2, 1, 0, 16, 5, 4, 16, 7, 6, 16, 8, 9, 16, 10, 11, 12, 13, 14, 15};
    for (unsigned i = 0; i < sizeof order; i++) {
        if (order[i] == 16) {
            *out++ = '-';
            continue;
        }
        *out++ = "0123456789abcdef"[p[order[i]] >> 4];
        *out++ = "0123456789abcdef"[p[order[i]] & 15];
    }
    *out = 0;
}

static uint32_t crc32(uint32_t sum, const unsigned char *p, size_t len)
{
    for (; len--; p++) {
        sum ^= *p;
        for (unsigned i = 0; i < 8; i++)
            sum = sum >> 1 ^ (sum & 1 ? 0xedb88320 : 0);
    }
    return sum;
}

// The header of a table, one of the two copies. Firmware takes the second one
// if the first is damaged, for example because the power failed as it was
// written, and so must we.
static const unsigned char *header(struct store *d, uint64_t sector)
{
    unsigned in = 0;
    if (sector > 1) { // peek cannot reach beyond the end
        in = PAGE_SIZE - d->sector;
        sector -= in / d->sector;
    }
    const unsigned char *p = d->port->peek(d, sector);
    return p && !memcmp(p + in, "EFI PART", 8) ? p + in : NULL;
}

static bool sound(struct store *d, uint64_t sector)
{
    const unsigned char *p = header(d, sector);
    unsigned len = p ? le(p + 12, 4) : 0;
    if (len < 92 || len > 512 || le(p + 24, 8) != sector)
        return false;
    unsigned char copy[512];
    memcpy(copy, p, len);
    memset(copy + 16, 0, 4);
    uint64_t at = le(p + 72, 8), left = le(p + 80, 4) * le(p + 84, 4);
    uint32_t sum = le(p + 16, 4), want = le(p + 88, 4), entries = ~0U;
    if (~crc32(~0U, copy, len) != sum || left > 1 << 20)
        return false;
    // The last piece may lie too close to the end for a whole page.
    for (unsigned size; left; left -= size, at += size / d->sector) {
        uint64_t total = d->size / d->sector, back = 0;
        size = left < PAGE_SIZE ? left : PAGE_SIZE;
        if (at >= total)
            return false;
        if (total - at < PAGE_SIZE / d->sector)
            back = PAGE_SIZE / d->sector - (total - at);
        if (size > PAGE_SIZE - back * d->sector || !(p = d->port->peek(d, at - back)))
            return false;
        entries = crc32(entries, p + back * d->sector, size);
    }
    return ~entries == want;
}

static void gpt(struct store *d)
{
    uint64_t last = d->size / d->sector - 1;
    bool second = !sound(d, 1) && sound(d, last);
    const unsigned char *p = header(d, second ? last : 1);
    if (!p)
        return;
    if (second)
        klog(KERN_WARN, "%s: damaged partition table, using its copy", d->parts->name);
    uint64_t at = le(p + 72, 8);
    unsigned count = le(p + 80, 4), size = le(p + 84, 4);
    if (size < 128 || size > PAGE_SIZE || size % 8 || !(p = d->port->peek(d, at)))
        return;
    for (unsigned i = 0; i < count && (i + 1) * size <= PAGE_SIZE && i + 1 < PARTS; i++) {
        const unsigned char *e = p + i * size;
        uint64_t first = le(e + 32, 8), last = le(e + 40, 8);
        if ((le(e, 8) || le(e + 8, 8)) && last >= first && last < d->size / d->sector) {
            add(d, i + 1, first, last - first + 1);
            uuid(d->parts[i + 1].uuid, e + 16);
            d->parts[i + 1].info.uuid = d->parts[i + 1].uuid;
        }
    }
}

// The boot sector of a file system may end in the same signature, but has code
// where a table has the four status bytes.
void parts_find(struct store *d)
{
    unsigned char table[64];
    const unsigned char *p = d->port->peek(d, 0);
    if (!p || p[510] != 0x55 || p[511] != 0xaa)
        return;
    memcpy(table, p + 446, sizeof table);
    for (unsigned i = 0; i < 4; i++)
        if (table[i * 16] & 0x7f)
            return;
    for (unsigned i = 0; i < 4; i++) {
        const unsigned char *e = table + i * 16;
        if (e[4] == 0xee) {
            gpt(d);
            return;
        }
        if (e[4] && e[4] != 5 && e[4] != 15) // not an extended one
            add(d, i + 1, le(e + 8, 4), le(e + 12, 4));
    }
}

// Like resizepart of Linux, but a partition never shrinks. The caller has
// changed the table itself.
int part_grow(struct store *d, int number, long start, long size)
{
    if (number < 1 || number >= PARTS || !d->parts[number].info.size)
        return -ENXIO;
    struct store_part *p = &d->parts[number];
    if (start < 0 || size < 0 || (size_t)start != p->info.start || size % d->sector)
        return -EINVAL;
    if ((size_t)size < p->info.size)
        return -EBUSY;
    if ((size_t)size > d->size - start)
        return -ENOSPC;
    for (struct store_part *o = d->parts + 1; o < d->parts + PARTS; o++)
        if (o != p && o->info.size && o->info.start > p->info.start && o->info.start < (size_t)(start + size))
            return -EBUSY;
    p->info.size = size;
    if (p == volume_part())
        volume_grown();
    return 0;
}

void parts_show(struct store *d)
{
    for (unsigned i = 0; i < PARTS; i++)
        if (d->parts[i].info.size)
            sysfs_block_add(&d->parts[i].info);
}

void parts_hide(struct store *d)
{
    for (unsigned i = PARTS; i--;)
        if (d->parts[i].info.size)
            sysfs_block_remove(&d->parts[i].info);
}
