// Growth of the root at boot, for images that start on a larger disk.
// grow_partition rewrites the GPT so that the last partition reaches the end
// of the disk, grow_volume runs resize2fs on it. If the power fails, the next
// boot goes on. One of the two copies of the table is whole at any time: the
// new one at the end is on the disk before the one at the start changes, and
// the kernel and the firmware use it when the first is damaged.
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/wait.h>
#include <unistd.h>
#include "grow.h"

#define MIB (1ul << 20)
#define ENTRIES_MOST 65536 // bytes of all entries, 16 KiB is usual

struct header {
    char magic[8];
    uint32_t revision, size, sum, reserved;
    uint64_t self, other, first, last;
    uint8_t disk[16];
    uint64_t entries;
    uint32_t count, entry_size, entries_sum;
} __attribute__((packed));
struct entry {
    uint8_t type[16], id[16];
    uint64_t first, last, flags;
};
// Those of linux/blkpg.h, which musl does not have.
struct resize { long long start, length; int number; char names[128]; };
struct blkpg { int op, flags, len; void *data; };
#define BLKPG 0x1269
#define RESIZE_PARTITION 3
struct table {
    struct header h;
    uint8_t sector[4096]; // with all of the header
    uint8_t *entries;
    size_t bytes; // of the entries, in whole sectors
    bool good;
};

static int disk;
static unsigned long unit; // bytes of a sector

static uint32_t crc32(const void *data, size_t len)
{
    uint32_t sum = ~0u;
    for (const uint8_t *p = data; len--; p++) {
        sum ^= *p;
        for (int i = 0; i < 8; i++)
            sum = sum >> 1 ^ (sum & 1 ? 0xedb88320 : 0);
    }
    return ~sum;
}

static bool transfer(bool write, void *data, size_t len, uint64_t sector)
{
    for (size_t done = 0; done < len;) {
        off_t at = sector * unit + done;
        ssize_t n = write ? pwrite(disk, (char *)data + done, len - done, at) : pread(disk, (char *)data + done, len - done, at);
        if (n <= 0 && !(n < 0 && errno == EINTR))
            return false;
        done += n > 0 ? n : 0;
    }
    return true;
}

static uint32_t header_sum(struct table *t)
{
    memcpy(t->sector, &t->h, sizeof t->h);
    memset(t->sector + 16, 0, 4);
    return crc32(t->sector, t->h.size);
}

static void load(struct table *t, uint64_t at)
{
    if (!transfer(false, t->sector, unit, at))
        return;
    memcpy(&t->h, t->sector, sizeof t->h);
    if (memcmp(t->h.magic, "EFI PART", 8) || t->h.size < sizeof t->h || t->h.size > unit || t->h.self != at ||
        header_sum(t) != t->h.sum || t->h.entry_size < 128 || t->h.entry_size % 8 ||
        (uint64_t)t->h.count * t->h.entry_size > ENTRIES_MOST)
        return;
    size_t len = t->h.count * t->h.entry_size;
    t->bytes = (len + unit - 1) / unit * unit;
    t->entries = calloc(1, t->bytes + unit);
    t->good = t->entries && transfer(false, t->entries, t->bytes, t->h.entries) &&
              crc32(t->entries, len) == t->h.entries_sum;
}

static bool store(struct table *t, uint64_t self, uint64_t other, uint64_t entries)
{
    t->h.self = self;
    t->h.other = other;
    t->h.entries = entries;
    t->h.entries_sum = crc32(t->entries, t->h.count * t->h.entry_size);
    t->h.sum = header_sum(t);
    memcpy(t->sector, &t->h, sizeof t->h);
    // One write for all, entries first at the end and last at the start.
    bool last = self > entries;
    uint8_t *all = malloc(t->bytes + unit);
    if (!all)
        return false;
    memcpy(all + (last ? t->bytes : 0), t->sector, unit);
    memcpy(all + (last ? 0 : unit), t->entries, t->bytes);
    bool ok = (last ? self * unit == entries * unit + t->bytes : entries == self + 1) &&
              transfer(true, all, t->bytes + unit, last ? entries : self) && !fsync(disk);
    free(all);
    return ok;
}

// The disk of a partition, and its number there.
static int split(const char *part, char *whole, size_t size)
{
    size_t len = strlen(part);
    while (len && part[len - 1] >= '0' && part[len - 1] <= '9')
        len--;
    int number = atoi(part + len);
    if (len > 1 && part[len - 1] == 'p' && part[len - 2] >= '0' && part[len - 2] <= '9')
        len--; // nvme0n1p2
    snprintf(whole, size, "%.*s", (int)len, part);
    return number;
}

static bool rewrite(int number, uint64_t total)
{
    struct table first = {0}, second = {0};
    load(&first, 1);
    load(&second, total - 1);
    struct table *t = first.good ? &first : &second;
    if (!t->good) {
        printf("[grow] no valid GPT\n");
        return false;
    }
    if (number < 1 || (uint32_t)number > t->h.count)
        return false;
    struct entry *own = (struct entry *)(t->entries + (number - 1) * t->h.entry_size);
    uint64_t usable = total - 1 - t->bytes / unit, align = MIB / unit, end = usable / align * align;
    for (uint32_t i = 0; i < t->h.count; i++) {
        struct entry *e = (struct entry *)(t->entries + i * t->h.entry_size);
        if (e != own && e->first > own->first) {
            printf("[grow] partition %d is not the last one\n", number);
            return false;
        }
    }
    bool larger = own->first && own->last + 1 < end;
    if (!larger && first.good && second.good && first.h.other == total - 1)
        return true;
    if (larger)
        own->last = end - 1;
    t->h.last = usable - 1;
    printf("[grow] writing a partition table for %lu MiB\n", (unsigned long)(total * unit / MIB));
    uint8_t record[4096];
    if (!store(t, total - 1, 1, usable) || !store(t, 1, total - 1, 2) || !transfer(false, record, unit, 0))
        return false;
    // The DOS table in front has one entry that covers the disk.
    uint32_t cover = total - 1 > UINT32_MAX ? UINT32_MAX : total - 1;
    if (record[446 + 4] == 0xee && memcmp(record + 446 + 12, &cover, 4)) {
        memcpy(record + 446 + 12, &cover, 4);
        if (!transfer(true, record, unit, 0) || fsync(disk))
            return false;
    }
    struct resize p = {.start = own->first * unit, .length = (own->last + 1 - own->first) * unit, .number = number};
    struct blkpg call = {.op = RESIZE_PARTITION, .len = sizeof p, .data = &p};
    return !ioctl(disk, BLKPG, &call);
}

bool grow_partition(const char *part)
{
    char whole[256];
    int number = split(part, whole, sizeof whole), size;
    uint64_t bytes;
    if (!number)
        return false;
    disk = open(whole, O_RDWR | O_CLOEXEC);
    if (disk < 0) {
        printf("[grow] %s: %s\n", whole, strerror(errno));
        return false;
    }
    bool ok = !ioctl(disk, BLKSSZGET, &size) && !ioctl(disk, BLKGETSIZE64, &bytes) && size >= 512 && size <= 4096 &&
              bytes > 64 * MIB;
    if (ok) {
        unit = size;
        ok = rewrite(number, bytes / unit);
    }
    if (!ok)
        printf("[grow] %s keeps its size: %s\n", part, strerror(errno));
    close(disk);
    return ok;
}

// Sizes in blocks of 4 KiB, those of our volumes. Without 64bit there are 32
// bits for a block number.
static bool sizes(const char *part, uint64_t *now, uint64_t *most)
{
    uint8_t super[1024];
    uint32_t low, high, features, shift;
    uint64_t bytes;
    int fd = open(part, O_RDONLY | O_CLOEXEC);
    bool ok = fd >= 0 && pread(fd, super, sizeof super, 1024) == sizeof super && super[56] == 0x53 && super[57] == 0xef &&
              !ioctl(fd, BLKGETSIZE64, &bytes);
    if (fd >= 0)
        close(fd);
    if (!ok)
        return false;
    memcpy(&low, super + 4, 4);
    memcpy(&shift, super + 24, 4);
    memcpy(&features, super + 96, 4);
    memcpy(&high, super + 336, 4);
    bool wide = features & 128;
    *now = low | (wide ? (uint64_t)high << 32 : 0);
    *most = bytes / 4096;
    if (!wide && *most > UINT32_MAX)
        *most = UINT32_MAX;
    return shift == 2;
}

// A few blocks at the end do not make a group, resize2fs would leave them.
bool grow_wanted(const char *part)
{
    uint64_t now, most;
    return sizes(part, &now, &most) && most > now && most - now >= 8192;
}

bool grow_volume(const char *part)
{
    uint64_t now, most;
    char size[32];
    if (!sizes(part, &now, &most))
        return false;
    snprintf(size, sizeof size, "%lu", (unsigned long)most);
    printf("[grow] %s from %lu to %lu MiB\n", part, (unsigned long)(now / 256), (unsigned long)(most / 256));
    pid_t pid = fork();
    if (!pid) {
        // Inode tables of new groups may wait where the volume can say so.
        setenv("RESIZE2FS_FORCE_LAZY_ITABLE_INIT", "1", 1);
        execl("/sbin/resize2fs", "resize2fs", part, size, (char *)NULL);
        printf("[grow] /sbin/resize2fs: %s\n", strerror(errno));
        _exit(127);
    }
    int status = -1;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || status) {
        printf("[grow] resize2fs failed (status 0x%x)\n", status);
        return false;
    }
    return true;
}
