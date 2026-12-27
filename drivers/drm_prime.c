// PRIME: dumb buffers as dma-buf descriptors. Any client that gets one, for
// example over a socket, turns it into a handle for the same memory. The
// descriptor can be mapped, seeked for its size and synchronized.
#include "drm.h"
#include <kernel/ipc.h>

// The inode only lends its size to lseek and has no pages to free.
static void prime_close(struct file *f)
{
    f->entry->node->size = 0;
    drm_unref(f->driver);
}

static int prime_map(struct file *f, size_t *offset, size_t len)
{
    struct drm_buffer *b = f->driver;
    if (*offset + len > b->gpu.pages * PAGE_SIZE)
        return -EINVAL;
    *offset += drm_offset(b);
    return 0;
}

static long prime_ioctl(struct task *t, struct file *f, unsigned cmd, uintptr_t arg)
{
    uint64_t flags;
    (void)f;
    if (cmd != 0x40086200) // DMA_BUF_IOCTL_SYNC, guest and host share caches
        return -ENOTTY;
    if (copy_from_user(&t->proc->mm->space, &flags, arg, 8))
        return -EFAULT;
    return (flags & ~7UL) || !(flags & 3) ? -EINVAL : 0;
}

static const struct cdev dmabuf = {
    .name = "dmabuf", .hidden = true, .mode = CHR | 0600, .close = prime_close, .ioctl = prime_ioctl,
    .map = prime_map, .page = drm_page};

void drm_prime_init(void) { cdev_add(&dmabuf); }

static int export(struct task *t, struct drm_client *c, uint32_t *v)
{
    struct drm_buffer *b = drm_handle(c, v[0]);
    if (!b)
        return -ENOENT;
    if (v[1] & ~(2U | CLOEXEC))
        return -EINVAL;
    struct dentry *d = shared_memory(0);
    if (!d)
        return -ENOMEM;
    d->node->mode = dmabuf.mode;
    d->node->device = CDEV;
    d->node->fdnum = cdev_id(&dmabuf);
    int fd = install(t, d, v[1]);
    release(d);
    if (fd < 0)
        return fd;
    getfile(t, fd)->driver = b;
    getfile(t, fd)->entry->node->size = b->gpu.pages * PAGE_SIZE;
    b->refs++;
    v[2] = fd;
    return 0;
}

// handle, flags, descriptor in both directions
int drm_prime_call(struct task *t, struct drm_client *c, unsigned nr, uint32_t *v)
{
    if (nr == 0x2d)
        return export(t, c, v);
    struct file *f = getfile(t, v[2]);
    if (!f)
        return -EBADF;
    if (!f->entry || cdev_of(f->entry->node) != &dmabuf)
        return -EINVAL;
    v[0] = drm_open_handle(c, f->driver);
    return 0;
}
