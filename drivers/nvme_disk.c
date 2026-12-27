// Namespaces of NVMe controllers as disks, /dev/nvme0n1 and nvme0n1p1. One of
// them may carry the ext4 volume, whose requests go to the controller side by
// side. The other nodes are those of store_raw.c, one command at a time.
#include "nvme.h"
#include <kernel/boot.h>
#include <kernel/disk.h>
#include <kernel/sysdev.h>

struct nvme_disk {
    struct store store;
    struct store_part parts[PARTS];
    struct nvme *controller;
    unsigned space, shift;
    struct nvme_job job; // of store
    char model[41], serial[21];
};
static struct nvme_disk *volume;
static struct nvme_job jobs[DISK_MOST];

static void fill(struct nvme_job *j, const struct nvme_disk *d, enum nvme_op op, uint64_t at)
{
    *j = (struct nvme_job){.op = op, .space = d->space, .shift = d->shift, .at = at};
}

static void volume_done(struct nvme_job *j)
{
    disk_finish(j - jobs, j->status);
}

static void volume_submit(unsigned slot, unsigned op, size_t block, void *const *pages, unsigned count)
{
    struct nvme_job *j = &jobs[slot];
    fill(j, volume, op == READ_BLOCK ? NVME_READ : op == WRITE_BLOCK ? NVME_WRITE : NVME_FLUSH,
         disk_info->start + block * PAGE_SIZE);
    for (unsigned i = 0; i < count; i++)
        j->pages[i] = physical(pages[i]);
    j->bytes = count * PAGE_SIZE;
    j->done = volume_done;
    nvme_submit(volume->controller, j);
}

static void volume_poll(void)
{
    nvme_poll(volume->controller);
}

static void volume_kick(void)
{
    nvme_kick(volume->controller);
}

static void finished(struct nvme_job *j)
{
    store_done(j->arg, !j->status);
}

static void start(struct store *s)
{
    struct nvme_disk *d = s->disk;
    struct nvme_job *j = &d->job;
    fill(j, d, s->op == SCSI_READ ? NVME_READ : s->op == SCSI_WRITE ? NVME_WRITE : NVME_FLUSH, s->at);
    unsigned count = 0;
    for (unsigned i = 0; s->op != SCSI_FLUSH && i < s->segments; i++) {
        j->bytes += s->data[i].size;
        for (unsigned at = 0; at < s->data[i].size; at += PAGE_SIZE)
            j->pages[count++] = s->data[i].pa + at;
    }
    j->done = finished;
    j->arg = s;
    nvme_submit(d->controller, j);
    nvme_kick(d->controller);
}

static const unsigned char *peek(struct store *s, uint64_t sector)
{
    static unsigned char page[PAGE_SIZE] __attribute__((aligned(PAGE_SIZE)));
    struct nvme_disk *d = s->disk;
    if (s->size < PAGE_SIZE || sector > (s->size - PAGE_SIZE) / s->sector)
        return NULL;
    fill(&d->job, d, NVME_READ, sector * s->sector);
    d->job.pages[0] = physical(page);
    d->job.bytes = PAGE_SIZE;
    return nvme_wait(d->controller, &d->job) ? page : NULL;
}

void nvme_disk(struct nvme *n, unsigned controller, unsigned space, unsigned shift, uint64_t sectors, const char *model,
               const char *serial)
{
    static const struct disk_lower lower = {volume_submit, volume_poll, volume_kick, DISK_MOST};
    static const struct store_port port = {.start = start, .peek = peek, .lower = &lower};
    static unsigned disks;
    struct nvme_disk *d = kmalloc(sizeof *d);
    if (!d || sectors > SIZE_MAX >> shift) {
        klog(KERN_WARN, "nvme%un%u: no memory", controller, space);
        return;
    }
    memset(d, 0, sizeof *d);
    d->controller = n;
    d->space = space;
    d->shift = shift;
    memcpy(d->model, model, sizeof d->model);
    memcpy(d->serial, serial, sizeof d->serial);
    struct store *s = &d->store;
    struct store_part *whole = d->parts;
    s->port = &port;
    s->disk = d;
    s->parts = whole;
    s->sector = 1U << shift;
    s->size = sectors << shift;
    s->live = true;
    text_add(whole->name, sizeof whole->name, "nvme");
    text_number(whole->name, sizeof whole->name, controller);
    text_add(whole->name, sizeof whole->name, "n");
    text_number(whole->name, sizeof whole->name, space);
    whole->store = s;
    whole->info = (struct sys_block){whole->name, "nvme", .major = 259, .minor = disks++ * PARTS, .sector = s->sector,
                                     .size = s->size, .model = d->model, .serial = d->serial};
    parts_find(s);
    if (volume_attach(s))
        volume = d;
    if (!raw_attach(s))
        klog(KERN_WARN, "%s: no memory for its nodes", whole->name);
    parts_show(s);
    klog(KERN_INFO, "%s: %s %s size=%lu bytes", whole->name, model, serial, s->size);
}
