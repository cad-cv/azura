// Modern virtio over MMIO or PCI. virtio_find negotiates VERSION_1 with the
// next device of a type, virtio_queue installs a split queue in low physical
// memory, virtio_start lets the device run.
#pragma once
#include <kernel/irq.h>
#include <kernel/user.h>
#include <arch/cpu.h>

struct pci;
struct virtio {
    volatile uint32_t *mmio;        // NULL on PCI
    volatile unsigned char *config; // device specific fields
    volatile unsigned char *common, *notify, *isr;
    unsigned step;                  // between the doorbells of two queues
    uint16_t doorbell[2];           // by queue number
    struct pci *pci;
    unsigned irq;                   // zero if polled
    bool msi;
};
static inline void barrier(void)
{
    sync_dma();
}
enum { VIRTIO_NET = 1, VIRTIO_BLK, VIRTIO_RNG = 4, VIRTIO_GPU = 16, VIRTIO_INPUT = 18 };
// *cursor starts at zero and remembers how far the search came.
bool virtio_find(struct virtio *, unsigned type, unsigned *cursor);
bool virtio_queue(struct virtio *, unsigned index, unsigned count,
                  const volatile void *desc, const volatile void *avail, const volatile void *used);
void virtio_start(struct virtio *); // DRIVER_OK, and interrupts unless polled
void virtio_notify(struct virtio *, unsigned queue);
void virtio_ack(struct virtio *); // in the interrupt handler, before reading a ring
static inline volatile uint32_t *virtio_config(struct virtio *v, unsigned offset)
{
    return (volatile uint32_t *)(v->config + offset);
}
