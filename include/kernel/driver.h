// Optional devices: character and raw block nodes under /dev plus the hooks
// that PCI, USB and virtio-gpu share. drivers/devices.c owns the
// table. An operation left out fails like it does on an unsuitable file.
#pragma once
#include <kernel/irq.h>
#include <kernel/vfs.h>

struct cdev {
    const char *name; // below /dev, with at most one directory
    unsigned mode;    // file type and permissions
    unsigned gid;     // 6 disk, 27 video, as in /etc/group
    unsigned major, minor;
    int (*open)(struct file *); // sets edges if the file can be polled
    void (*close)(struct file *); // the last descriptor is gone
    long (*read)(struct task *, struct file *, uintptr_t, size_t, long *, bool partial);
    long (*write)(struct task *, struct file *, uintptr_t, size_t, long *, bool partial);
    long (*ioctl)(struct task *, struct file *, unsigned, uintptr_t);
    int (*events)(struct file *);
    int (*sync)(struct task *, struct file *);
    // Move whole pages for swap, done runs later. At most DISK_SLOTS at a time.
    void (*swap)(const struct cdev *, unsigned op, size_t offset, void *const *pages, unsigned count,
                 void (*done)(void *, bool), void *arg);
    size_t (*size)(const struct cdev *); // zero once removed
    int (*map)(struct file *, size_t *offset, size_t len); // may this range be mapped, and where is it for page()
    bool hidden; // no node, files are made by the driver. Their inode has the size
    uintptr_t (*page)(size_t offset);                     // frame behind it
};
void cdev_add(const struct cdev *);
unsigned cdev_id(const struct cdev *); // fdnum of its nodes
void cdev_remove(const struct cdev *);
const struct cdev *cdev_of(struct inode *);
int cdev_nodes(struct dentry *devfs); // for a new devfs instance
long cdev_control(struct task *, struct file *, unsigned, uintptr_t);
long cdev_io(struct task *, struct file *, uintptr_t, size_t, bool write, long *, bool partial);
int cdev_open(struct file *);
void cdev_close(struct file *);
int cdev_events(struct file *);
bool cdev_seekable(struct inode *);
unsigned device_number(struct inode *); // st_rdev, zero for ordinary files
// How Linux packs both numbers.
#define DEVICE(major, minor) (((minor) & 0xffU) | (major) << 8 | ((minor) & ~0xffU) << 12)
#define DEVICE_MAJOR(device) ((device) >> 8 & 0xfff)
#define DEVICE_MINOR(device) (((device) & 0xff) | ((device) >> 12 & 0xfff00))
void devfs_each(void (*)(struct dentry *, const void *), const void *);
int devfs_node(struct dentry *devfs, const char *name, unsigned mode, unsigned gid,
               unsigned device, unsigned id);
void devfs_unlink(struct dentry *devfs, const char *name, unsigned device);

void drivers_init(void);
bool drivers_irq(unsigned id);
void drivers_tick(void);     // 100 Hz, interrupts masked
extern bool drivers_pending; // set in interrupts, drivers_work runs from the scheduler
void drivers_work(void);
void volume_rescue(void); // instead of drivers_work while disk_owner is parked

// PCI. Drivers look for their functions in the list that pci_scan makes.
struct pci {
    uintptr_t config; // configuration space of this function, zero for that behind ports
    uint16_t vendor, device;
    unsigned class, irq;
    bool msi;
    uint16_t bus; // with the segment above
    unsigned char slot, function;
    uintptr_t bar[6];
    size_t bar_size[6];
};
void pci_scan(void); // the first call does the work
struct pci *pci_function(unsigned i); // or NULL
unsigned pci_capability(struct pci *, unsigned id, unsigned after);
unsigned pci_interrupt(struct pci *, bool *msi);
unsigned pci_vector(struct pci *, unsigned entry); // of MSI-X, one more than that of pci_interrupt, or 0
uint32_t pci_read(struct pci *, unsigned offset);
void pci_write(struct pci *, unsigned offset, uint32_t value);
volatile void *pci_map(struct pci *, unsigned bar); // NULL without memory there
volatile void *pci_map_combining(struct pci *, unsigned bar); // for long writes, if that can be
// Where the host bridge has its configuration space and free 32-bit memory. lines
// are interrupt numbers by device modulo 4 and pin, zero without INTx.
#define PCI_SPACES 32
struct pci_host {
    uintptr_t config, memory, end;
    unsigned buses, lines[4][4];
    // Set where firmware has numbered the buses and placed the devices. Then
    // these are the windows for configuration, each one for some buses.
    bool assigned;
    unsigned nspaces;
    struct pci_space { uintptr_t base; uint16_t first, last; } space[PCI_SPACES];
};
uint32_t pci_port_read(unsigned address); // configuration through ports, per architecture
void pci_port_write(unsigned address, uint32_t value);
// fw_cfg of QEMU: choose an item, read on in it, start the transfer described
// at pa in big-endian numbers.
void fw_select(unsigned key);
void fw_read(void *dst, unsigned len);
void fw_dma(uintptr_t pa);
bool pci_find_host(struct pci_host *); // per architecture
bool devices_irq(unsigned id); // everyone who may have raised it looks
void map_device(uintptr_t pa, size_t size); // whole 2 MiB or 1 GiB blocks
void nvme_probe(struct pci *);
bool nvme_irq(unsigned id);
void nvme_stop(void); // before power goes away
void xhci_probe(struct pci *);
bool xhci_irq(unsigned id);
void xhci_work(void);
void xhci_tick(void);
bool xhci_active(void);

bool gpu_init(void);
bool gpu_irq(unsigned id);
void gpu_tick(void);
bool gpu_active(void);
bool drivers_active(void); // something needs every tick
void gpu_work(void);
int gpu_fb_ioctl(struct space *, unsigned, uintptr_t);
void gpu_fb_dirty(void);

// Another transport behind the block cache. submit copies its arguments and
// reports each slot through disk_finish later, never before returning.
struct disk_lower {
    void (*submit)(unsigned slot, unsigned op, size_t block, void *const *pages, unsigned count);
    void (*poll)(void);
    void (*kick)(void); // begin with what was submitted, or NULL
    unsigned slots; // up to DISK_MOST
};
extern const struct disk_lower *disk_lower;
extern const struct sys_block *disk_info; // what carries the volume
#define disk_name disk_info->name
void disk_finish(unsigned slot, unsigned status);

// Input devices that are not virtio-input. Returns a handle or -1.
struct input_info {
    char name[64];
    uint16_t id[4]; // bus, vendor, product, version
    unsigned char bits[4][96];
    int abs_max[2];
};
int input_register(const struct input_info *);
void input_unregister(int);
void input_event(int, unsigned type, unsigned code, int value);
void input_flush(int); // SYN_REPORT and wake readers

// Entries of /sys/block. The structure stays valid until it is removed.
struct disk_stats;
struct sys_block {
    const char *name, *bus; // vda, virtio
    const struct sys_block *parent; // the disk of a partition
    unsigned major, minor, sector;
    bool removable;
    size_t start, size; // bytes
    struct disk_stats *stats; // or NULL
    const char *model, *serial, *uuid; // or NULL, uuid is that of a partition
};
void sysfs_block_add(const struct sys_block *);
void sysfs_block_remove(const struct sys_block *);
void sysfs_each(void (*)(struct dentry *, const void *), const void *);
void prune_node(struct dentry *); // detach a generated entry with all below it
