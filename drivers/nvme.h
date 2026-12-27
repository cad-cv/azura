// NVMe between its two halves: nvme.c runs controllers and their queues,
// nvme_disk.c turns namespaces into disks.
#pragma once
#include "store.h"

struct nvme;
enum nvme_op { NVME_FLUSH, NVME_WRITE, NVME_READ };
// One transfer of whole pages, where only the last may be shorter. It goes out
// as several commands if the controller takes less at a time.
struct nvme_job {
    struct nvme_job *next;
    enum nvme_op op;
    unsigned space, shift; // namespace and the size of its sectors
    uint64_t at;           // bytes
    uintptr_t pages[32];
    unsigned bytes, sent, left, status; // left counts commands under way
    void (*done)(struct nvme_job *);    // from an interrupt or nvme_poll
    void *arg;
};
void nvme_submit(struct nvme *, struct nvme_job *);
void nvme_kick(struct nvme *); // ring for what was submitted
void nvme_poll(struct nvme *);
bool nvme_wait(struct nvme *, struct nvme_job *); // carry it out now, while booting
// One namespace was found.
void nvme_disk(struct nvme *, unsigned controller, unsigned space, unsigned shift, uint64_t sectors, const char *model,
               const char *serial);
