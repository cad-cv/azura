// vfs_init unpacks the trusted newc boot archive and mounts devfs and proc.
// An archive with /init mounts the root disk itself and hands it over with
// MS_MOVE. Without /init the kernel mounts the root= disk directly.
#include <kernel/smp.h>
#include <kernel/notify.h>
#include <kernel/net.h>
#include <kernel/disk.h>
#include <kernel/vfs.h>
#include <kernel/driver.h>
#include <kernel/boot.h>
#include <kernel/nodefs.h>
#include <kernel/mount.h>
#include <kernel/cgroup.h>

struct dentry *vfs_root;

// Groups as in /etc/group: tty 5 and video 27.
static const struct {
    const char *name;
    enum device device;
    unsigned mode, group, rdev;
} nodes[] = {
    {"null", NUL, 0666, 0, 0x103},      {"zero", ZERO, 0666, 0, 0x105},   {"full", FULL, 0666, 0, 0x107},
    {"random", RANDOM, 0666, 0, 0x108}, {"urandom", RANDOM, 0666, 0, 0x109},
    {"console", SERIAL, 0600, 5, 0x501}, {"tty", SERIAL, 0666, 5, 0x500}, {"kmsg", KMSG, 0644, 0, 0x10b},
    {"fb0", RAMFB, 0660, 27, 0x1d00},   {"ptmx", PTMX, 0666, 5, 0x502},
};

// Nodes outside /dev reach the memory devices. Terminals and disks need more
// state than an inode and stay in /dev.
void node_device(struct inode *n, unsigned rdev)
{
    n->rdev = rdev;
    for (unsigned i = 0; i < sizeof nodes / sizeof *nodes; i++)
        if ((n->mode & 0170000) == CHR && nodes[i].rdev == rdev && rdev >> 8 == 1)
            n->device = nodes[i].device;
}

int fs_populate(struct dentry *root, enum fs_kind kind)
{
    if (kind == DEVFS) {
        if (disk_blocks) {
            struct dentry *disk = create(root, disk_name, 0060660, NULL);
            if (!disk)
                return -ENOMEM;
            disk->node->device = VDA;
            disk->node->gid = 6; // disk
            disk->node->size = disk_blocks * PAGE_SIZE;
        }
        for (unsigned i = 0; i < sizeof nodes / sizeof *nodes; i++) {
            struct dentry *d = create(root, nodes[i].name, CHR | nodes[i].mode, NULL);
            if (!d)
                return -ENOMEM;
            d->node->device = nodes[i].device;
            d->node->rdev = nodes[i].rdev;
            d->node->gid = nodes[i].group;
            if (nodes[i].device == RAMFB && fb_base)
                d->node->size = FB_SIZE;
        }
        // devpts mounts show this directory and expect a ptmx of its own in it.
        struct dentry *pts = create(root, "pts", DIR | 0755, NULL),
                      *ptmx = pts ? create(pts, "ptmx", CHR | 0666, NULL) : NULL;
        if (!ptmx)
            return -ENOMEM;
        ptmx->node->device = PTMX;
        ptmx->node->rdev = 0x502;
        ptmx->node->gid = 5;
        if (!create(root, "shm", DIR | 01777, NULL)) // for shm_open, init mounts a tmpfs on it
            return -ENOMEM;
        struct dentry *fd = create(root, "fd", LINK | 0777, NULL);
        if (!fd)
            return -ENOMEM;
        fd->node->device = DEV_FD;
        int err = input_nodes(root);
        return err ? err : cdev_nodes(root);
    }
    if (kind == PROCFS)
        root->node->ino = 1; // runc trusts no other root
    return kind == SYSFS ? sysfs_populate(root) : 0;
}

// Mount on a directory while there is no process yet.
static int boot_mount(struct task *t, const char *path, enum fs_kind kind)
{
    static const char *const names[] = {"tmpfs", "devtmpfs", "proc", "ext4", "sysfs"};
    struct lookup r;
    int err = lookup_path(t, CWD, path, true, &r);
    if (err || TYPE(r.entry) != DIR)
        return err ? err : -ENOTDIR;
    struct superblock *sb = NULL;
    struct dentry *root = kind == CGROUPFS ? cgroup_tree(NULL, &sb) : NULL;
    if (kind != CGROUPFS) {
        if (!(sb = sb_new(kind, names[kind])) || !(sb->root = root = create(NULL, "", DIR | 0755, NULL)))
            return -ENOMEM;
        root->node->sb = sb;
        if ((err = fs_populate(root, kind)))
            return err;
    }
    if (!root)
        return -ENOMEM;
    if (kind == PROCFS)
        sb->info = ns_get(&init_pidns.ns);
    struct mount *m = mount_new(sb, root, 0);
    if (!m)
        return -ENOMEM;
    mount_attach(m, r.mnt, r.entry, &init_mntns);
    return 0;
}

static struct superblock *boot_root(enum fs_kind kind)
{
    char device[32] = "/dev/";
    for (unsigned i = 0; disk_name[i] && i < sizeof device - 6; i++)
        device[5 + i] = disk_name[i];
    struct superblock *sb = sb_new(kind, kind == EXT4 ? device : "tmpfs");
    if (!sb || !(vfs_root = sb->root = create(NULL, "", DIR | 0755, NULL)))
        panic("root");
    vfs_root->node->sb = sb;
    return sb;
}

static unsigned field(const char *p)
{
    unsigned value = 0;
    for (int i = 0; i < 8; i++) {
        unsigned c = p[i];
        if (c >= '0' && c <= '9')
            c -= '0';
        else if ((c | 32) >= 'a' && (c | 32) <= 'f')
            c = (c | 32) - 'a' + 10;
        else
            panic("bad newc field");
        value = value * 16 + c;
    }
    return value;
}

struct member {
    const char *name, *data;
    unsigned mode;
    size_t size;
};

// Read the archive member at *off and advance. False at the trailer.
static bool member(size_t *off, struct member *m)
{
    extern const char archive_start[], archive_end[];
    size_t len = archive_end - archive_start;
    if (*off + 110 > len)
        panic("newc trailer");
    const char *h = archive_start + *off;
    for (int i = 0; i < 6; i++)
        if (h[i] != "070701"[i])
            panic("newc magic");
    size_t namesz = field(h + 94), data = (*off + 110 + namesz + 3) & ~3UL;
    *m = (struct member){h + 110, archive_start + data, field(h + 14), field(h + 54)};
    if (!namesz || namesz > PATHLEN || data + m->size > len || m->name[namesz - 1])
        panic("newc bounds");
    *off = (data + m->size + 3) & ~3UL;
    return !same(m->name, "TRAILER!!!");
}

bool early_init(void)
{
    struct member m;
    for (size_t off = 0; member(&off, &m);)
        if (same(m.name, "init"))
            return (m.mode & 0170000) == REG;
    return false;
}

static void unpack(struct task *t)
{
    struct member m;
    for (size_t off = 0; member(&off, &m);) {
        struct lookup r;
        if (resolve(t, CWD, m.name, false, &r) != -ENOENT || !r.parent ||
            ((m.mode & 0170000) == LINK && m.size >= PATHLEN))
            panic("newc path");
        struct dentry *d = create(r.parent, r.name, m.mode, NULL);
        if (!d || resize(d->node, m.size) || inode_copy(d->node, 0, (void *)m.data, m.size, true))
            panic("newc memory");
    }
}

void vfs_init(void)
{
    if (vfs_root)
        return;
    smp_prepare();
    places_prepare();
    bool readonly;
    bool root_disk = disk_root(&readonly);
    fb_init();
    input_init();
    cache_setup();
    disk_init();
    drivers_init();
    net_init();
#ifndef CONFIG_KTEST
    log_boot();
#endif
    struct task boot = {0};
    struct dentry *d;
    struct superblock *sb = NULL;
    if (disk_blocks && root_disk && same(disk_name, root_name) && !early_init()) {
        timer_setup();
        sb = boot_root(EXT4);
        int err = ext_mount(vfs_root, true);
        boot.root = boot.cwd = vfs_root;
        init_mntns.root = mount_new(sb, vfs_root, 0);
        const char *needed[] = {"/dev", "/proc", "/tmp", "/run"};
        for (unsigned i = 0; !err && i < 4; i++)
            err = lookup(&boot, CWD, needed[i], true, &d) || TYPE(d) != DIR;
        if (!err && !lookup(&boot, CWD, "/sbin/init", true, &d) && TYPE(d) == REG) {
            if (!readonly)
                ext_remount(false);
            klog_legacy("[ext4] root=/dev/%s %s", disk_name, ext_writable ? "rw" : "ro");
        } else {
            klog(KERN_WARN, "[ext4] falling back to initramfs");
            sb->info = sb; // nothing to write back
            mnt_put(init_mntns.root);
            sb = NULL;
        }
    }
    if (!sb) {
        sb = boot_root(TMPFS);
        init_mntns.root = mount_new(sb, vfs_root, 0);
        boot.root = boot.cwd = vfs_root;
    }
    if (!init_mntns.root)
        panic("root mount");
    init_mntns.root->ns = &init_mntns;
    if (!vfs_root->node->ext)
        unpack(&boot);
    else
        klog(KERN_INFO, "ext4 root %s (%s)", ext_writable ? "rw" : "ro",
             readonly ? "requested ro" : ext_writable ? "clean, supported" : "write check failed");
    if (boot_mount(&boot, "/dev", DEVFS) || boot_mount(&boot, "/proc", PROCFS))
        panic("boot mount");
    if (vfs_root->node->ext && (boot_mount(&boot, "/tmp", TMPFS) || boot_mount(&boot, "/run", TMPFS)))
        panic("volatile mounts");
    // Older disks may lack the directory.
    if (!lookup(&boot, CWD, "/sys", true, &d) && TYPE(d) == DIR &&
        (boot_mount(&boot, "/sys", SYSFS) || boot_mount(&boot, "/sys/fs/cgroup", CGROUPFS)))
        klog(KERN_WARN, "no sysfs");
}
