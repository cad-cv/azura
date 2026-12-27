// Table of optional device nodes.
#include <kernel/driver.h>
#include <kernel/poll.h>
#include <kernel/notify.h>
#include <kernel/boot.h>
#include <kernel/disk.h>
#include <kernel/net.h>

#define NODES 1024
static const struct cdev *table[NODES];
bool drivers_pending;
static bool active;

const struct cdev *cdev_of(struct inode *n)
{
    return n->device == CDEV ? table[n->fdnum] : NULL;
}

struct cdev_node { const struct cdev *d; unsigned id; };

static void publish(struct dentry *root, const void *arg)
{
    const struct cdev_node *n = arg;
    if (devfs_node(root, n->d->name, n->d->mode, n->d->gid, CDEV, n->id))
        klog(KERN_WARN, "devfs: no memory for %s", n->d->name);
}

static void withdraw(struct dentry *root, const void *arg)
{
    devfs_unlink(root, ((const struct cdev *)arg)->name, CDEV);
}

// A device that returns finds its old number, since open files keep it.
void cdev_add(const struct cdev *d)
{
    unsigned id = 0;
    while (id < NODES && table[id] && table[id] != d)
        id++;
    if (id == NODES)
        return;
    table[id] = d;
    struct cdev_node n = {d, id};
    if (!d->hidden)
        devfs_each(publish, &n);
}

unsigned cdev_id(const struct cdev *d)
{
    unsigned id = 0;
    while (id < NODES - 1 && table[id] != d)
        id++;
    return id;
}

void cdev_remove(const struct cdev *d)
{
    devfs_each(withdraw, d);
}

// Nodes appear in every devfs instance, also in ones mounted later. A size of
// zero marks removed storage.
int cdev_nodes(struct dentry *root)
{
    for (unsigned id = 0; id < NODES && table[id]; id++) {
        const struct cdev *d = table[id];
        if (d->hidden || (d->size && !d->size(d)))
            continue;
        int err = devfs_node(root, d->name, d->mode, d->gid, CDEV, id);
        if (err)
            return err;
    }
    return 0;
}

int cdev_open(struct file *f)
{
    const struct cdev *d = cdev_of(f->entry->node);
    return d->open ? d->open(f) : 0;
}

void cdev_close(struct file *f)
{
    const struct cdev *d = cdev_of(f->entry->node);
    if (d->close && !(f->flags & PATH_ONLY))
        d->close(f);
}

long cdev_io(struct task *t, struct file *f, uintptr_t p, size_t len, bool write,
             long *offset, bool partial)
{
    const struct cdev *d = cdev_of(f->entry->node);
    if (write)
        return d->write ? d->write(t, f, p, len, offset, partial) : -EINVAL;
    return d->read ? d->read(t, f, p, len, offset, partial) : -EINVAL;
}

long cdev_control(struct task *t, struct file *f, unsigned cmd, uintptr_t arg)
{
    const struct cdev *d = cdev_of(f->entry->node);
    return d->ioctl ? d->ioctl(t, f, cmd, arg) : -ENOTTY;
}

int cdev_events(struct file *f)
{
    const struct cdev *d = cdev_of(f->entry->node);
    return d->events ? d->events(f) : POLL_IN | POLL_OUT;
}

bool cdev_seekable(struct inode *n)
{
    const struct cdev *d = cdev_of(n);
    return d && (d->size || d->hidden);
}

unsigned device_number(struct inode *n)
{
    const struct cdev *d = cdev_of(n);
    switch (n->device) {
    case CDEV: return DEVICE(d->major, d->minor);
    case VDA: return DEVICE(disk_info->major, disk_info->minor);
    case RAMFB: return 29 << 8;
    case EVDEV: return 13 << 8 | (64 + n->fdnum);
    default: return n->rdev;
    }
}

void drivers_init(void)
{
    gpu_init();
    pci_scan();
    struct pci *p;
    for (unsigned i = 0; (p = pci_function(i)); i++)
        if (p->class == 0x0c0330)
            xhci_probe(p);
        else if (p->class == 0x010802)
            nvme_probe(p);
    active = true;
}

bool drivers_irq(unsigned id)
{
    bool found = gpu_irq(id);
    found |= nvme_irq(id);
    return xhci_irq(id) || found;
}

void drivers_tick(void)
{
    if (!active)
        return;
    gpu_tick();
    xhci_tick();
}

bool drivers_active(void)
{
    return active && (gpu_active() || xhci_active());
}

void drivers_work(void)
{
    drivers_pending = false;
    power_work();
    xhci_work();
    gpu_work();
}

static struct dentry *child(struct dentry *dir, const char *name)
{
    struct dentry *d = dir->children;
    while (d && !same(d->name, name))
        d = d->next;
    return d;
}

// Split "input/event0" into its directory, created on demand, and the leaf.
static struct dentry *directory(struct dentry *root, const char **name, bool make)
{
    char part[32];
    for (unsigned i = 0; (*name)[i] && i < sizeof part; i++) {
        part[i] = (*name)[i];
        if (part[i] != '/')
            continue;
        part[i] = 0;
        *name += i + 1;
        struct dentry *d = child(root, part);
        return d || !make ? d : create(root, part, DIR | 0755, NULL);
    }
    return root;
}

int devfs_node(struct dentry *root, const char *name, unsigned mode, unsigned gid,
               unsigned device, unsigned id)
{
    struct dentry *dir = directory(root, &name, true);
    if (!dir)
        return -ENOMEM;
    struct dentry *d = child(dir, name);
    if (d)
        return 0;
    d = create(dir, name, mode, NULL);
    if (!d)
        return -ENOMEM;
    d->node->device = device;
    d->node->fdnum = id;
    d->node->gid = gid;
    notify_entry(d, N_CREATE, 0);
    return 0;
}

// root may have put something else in its place.
void devfs_unlink(struct dentry *root, const char *name, unsigned device)
{
    struct dentry *dir = directory(root, &name, false), *d = dir ? child(dir, name) : NULL;
    if (d && d->node->device == device)
        prune_node(d);
}

// PCI devices share lines, so everyone looks.
bool devices_irq(unsigned id)
{
    bool found = disk_irq(id);
    found |= input_irq(id);
    found |= net_irq(id);
    found |= drivers_irq(id);
    return found;
}
