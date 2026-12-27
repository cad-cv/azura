// The read-only sysfs mounted on /sys: CPUs, disks (sysfs_block_add) and, from
// net/sysfs.c, network interfaces. Devices live below /sys/devices, the
// class and block directories hold links to them as on Linux.
#include <kernel/ksm.h>
#include <kernel/nodefs.h>
#include <kernel/disk.h>
#include <kernel/smp.h>
#include <kernel/driver.h>
#include <kernel/boot.h>
#include <kernel/sysdev.h>

static void cpu_range(struct inode *n)
{
    unsigned count = n->arg ? n->arg : cpu_count;
    emit(count > 1 ? "0-%u\n" : "%u\n", count - 1);
}

static void number(struct inode *n)
{
    emit("%l\n", (uint64_t)n->arg);
}

// Groups of 32 bits, the highest first. A negative number means that many.
static void cpu_mask(struct inode *n)
{
    long arg = n->arg;
    for (unsigned w = (gic_cpus() + 31) / 32; w--;) {
        uint32_t bits = arg >= 0 ? (arg / 32 == w ? 1u << arg % 32 : 0) :
                        -arg >= 32L * (w + 1) ? ~0u : -arg > 32L * w ? (1u << (-arg - 32L * w)) - 1 : 0;
        emit(gic_cpus() > 32 ? "%08x%s" : "%x%s", (uint64_t)bits, w ? "," : "\n");
    }
}

static bool cpus_populate(struct dentry *root)
{
    struct dentry *dir = node_path(root, "devices/system/cpu");
    unsigned present = gic_cpus();
    if (present > MAX_CPUS)
        present = MAX_CPUS;
    bool ok = node_file(dir, "online", cpu_range, 0) && node_file(dir, "present", cpu_range, present) &&
              node_file(dir, "possible", cpu_range, present) &&
              node_file(dir, "offline", node_text, (uintptr_t)"") &&
              node_file(dir, "kernel_max", number, MAX_CPUS - 1);
    for (unsigned i = 0; ok && i < present; i++) {
        char name[] = "cpu0000", *end = name + 3;
        for (unsigned unit = i > 999 ? 1000 : i > 99 ? 100 : i > 9 ? 10 : 1; unit; unit /= 10)
            *end++ = '0' + i / unit % 10;
        *end = 0;
        struct dentry *t = node_dir(node_dir(dir, name), "topology");
        ok = node_file(t, "core_id", number, i) && node_file(t, "physical_package_id", number, 0) &&
             node_file(t, "thread_siblings", cpu_mask, i) &&
             node_file(t, "thread_siblings_list", number, i) &&
             node_file(t, "core_cpus_list", number, i) &&
             node_file(t, "core_siblings", cpu_mask, -(long)present) &&
             node_file(t, "core_siblings_list", cpu_range, present) &&
             node_file(t, "package_cpus_list", cpu_range, present);
    }
    return ok;
}

#define BLOCKS 1024
static const struct sys_block *blocks[BLOCKS];

static const struct sys_block *block(struct inode *n)
{
    return (const struct sys_block *)n->arg;
}

// The seventeen counters of Linux's block stat file.
static void disk_stat(struct inode *n)
{
    static const struct disk_stats none;
    const struct disk_stats *d = block(n)->stats ? block(n)->stats : &none;
    emit("%l 0 %l %l %l 0 %l %l %u %l %l 0 0 0 0 %l %l\n", d->ios[0], d->sectors[0],
         d->ns[0] / 1000000, d->ios[1], d->sectors[1], d->ns[1] / 1000000, d->inflight,
         d->busy_ns / 1000000, (d->ns[0] + d->ns[1] + d->ns[2]) / 1000000, d->ios[2],
         d->ns[2] / 1000000);
}

static void disk_dev(struct inode *n)
{
    emit("%u:%u\n", block(n)->major, block(n)->minor);
}

static void disk_event(struct inode *n)
{
    emit("MAJOR=%u\nMINOR=%u\nDEVNAME=%s\nDEVTYPE=%s\n", block(n)->major, block(n)->minor,
         block(n)->name, block(n)->parent ? "partition" : "disk");
    if (block(n)->parent)
        emit("PARTN=%u\n", block(n)->minor % 16);
    if (block(n)->uuid)
        emit("PARTUUID=%s\n", block(n)->uuid);
}

static void disk_text(struct inode *n)
{
    emit("%s\n", (const char *)n->arg);
}

static void append(char *out, const char *text)
{
    memcpy(out + length(out), text, length(text) + 1);
}

// A partition is a directory below its disk, but a peer of it in the lists.
static void block_path(char *path, const struct sys_block *b)
{
    append(path, "devices/platform/");
    append(path, b->bus);
    append(path, "/block/");
    if (b->parent) {
        append(path, b->parent->name);
        append(path, "/");
    }
    append(path, b->name);
}

static bool block_node(struct dentry *root, const struct sys_block *b)
{
    char path[96] = "", link[96] = "../../", dev[16] = "";
    block_path(path, b);
    append(link, path);
    text_number(dev, sizeof dev, b->major);
    append(dev, ":");
    text_number(dev, sizeof dev, b->minor);
    struct dentry *dir = node_path(root, path);
    bool ok = node_file(dir, "size", number, b->size / 512) && node_file(dir, "dev", disk_dev, (uintptr_t)b) &&
              sysdev_uevent(dir, "class/block", disk_event, (uintptr_t)b) && node_file(dir, "ro", number, 0) &&
              node_file(dir, "stat", disk_stat, (uintptr_t)b) && node_dir(dir, "holders") &&
              node_link(node_path(root, "class/block"), b->name, link) &&
              node_link(node_path(root, "dev/block"), dev, link);
    if (b->parent)
        return ok && node_file(dir, "partition", number, b->minor % 16) &&
               node_file(dir, "start", number, b->start / 512);
    if (ok && b->model) {
        struct dentry *device = node_dir(dir, "device");
        ok = node_file(device, "model", disk_text, (uintptr_t)b->model) &&
             node_file(device, "serial", disk_text, (uintptr_t)b->serial);
    }
    struct dentry *queue = ok ? node_dir(dir, "queue") : NULL;
    return node_file(dir, "removable", number, b->removable) && node_file(dir, "hidden", number, 0) &&
           node_file(dir, "range", number, 16) && node_dir(dir, "slaves") &&
           node_file(queue, "rotational", number, !same(b->bus, "nvme")) &&
           node_file(queue, "logical_block_size", number, b->sector) &&
           node_file(queue, "physical_block_size", number, b->sector) &&
           node_file(queue, "hw_sector_size", number, b->sector) &&
           node_file(queue, "max_sectors_kb", number, DISK_SEGMENTS * PAGE_SIZE / 1024) &&
           node_file(queue, "read_ahead_kb", number, DISK_SEGMENTS * PAGE_SIZE / 1024) &&
           node_link(node_path(root, "block"), b->name, link + 3);
}

static void appear(struct dentry *root, const void *b)
{
    if (!block_node(root, b))
        klog(KERN_WARN, "sysfs: no memory for %s", ((const struct sys_block *)b)->name);
}

static struct dentry *child(struct dentry *dir, const char *name)
{
    struct dentry *d = dir ? dir->children : NULL;
    while (d && !same(d->name, name))
        d = d->next;
    return d;
}

// Everything that shows this disk or links to its directory.
static void vanish(struct dentry *root, const void *arg)
{
    const struct sys_block *b = arg;
    char path[64] = "devices/platform/", target[96];
    append(path, b->bus);
    append(path, "/block");
    prune_node(child(child(root, "block"), b->name));
    prune_node(child(node_path(root, "class/block"), b->name));
    struct dentry *links = node_path(root, "dev/block"), *dir = node_path(root, path);
    for (struct dentry *d = links ? links->children : NULL, *next; d; d = next) {
        next = d->next;
        size_t n = d->node->size, tail = length(b->name);
        if (n >= sizeof target || n <= tail)
            continue;
        inode_copy(d->node, 0, target, n, false);
        target[n] = 0;
        if (target[n - tail - 1] == '/' && same(target + n - tail, b->name))
            prune_node(d);
    }
    prune_node(child(b->parent ? child(dir, b->parent->name) : dir, b->name));
}

static void block_announce(const struct sys_block *b, const char *action)
{
    char path[96] = "";
    block_path(path, b);
    sysdev_announce(path, action, NULL);
}

// Disks come before their partitions and leave after them.
void sysfs_block_add(const struct sys_block *b)
{
    for (unsigned i = 0; i < BLOCKS; i++)
        if (!blocks[i]) {
            blocks[i] = b;
            sysfs_each(appear, b);
            block_announce(b, "add");
            return;
        }
}

void sysfs_block_remove(const struct sys_block *b)
{
    for (unsigned i = 0; i < BLOCKS; i++)
        if (blocks[i] == b) {
            blocks[i] = NULL;
            block_announce(b, "remove");
            sysfs_each(vanish, b);
        }
}

static bool disks_populate(struct dentry *root)
{
    if (!node_path(root, "block") || !node_path(root, "class/block"))
        return false;
    for (unsigned part = 0; part < 2; part++)
        for (unsigned i = 0; i < BLOCKS; i++)
            if (blocks[i] && !blocks[i]->parent == !part && !block_node(root, blocks[i]))
                return false;
    return true;
}

int sysfs_populate(struct dentry *root)
{
    // cgroup2 has its usual mount point here.
    return cpus_populate(root) && disks_populate(root) && huge_sysfs(root) && ksm_sysfs(root) && sysfs_net(root) &&
           input_sysfs(root) && drm_sysfs(root) &&
           node_path(root, "fs/cgroup") ? 0 : -ENOMEM;
}
