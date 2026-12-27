// The Elastic Network Adapter of EC2, between its halves: ena.c talks to the
// device through the admin queue, ena_ring.c moves packets.
#pragma once
#include <kernel/driver.h>

#define ENA_TX 256 // entries of the rings, powers of two
#define ENA_RX 512
#define ENA_ENTRY 128 // of a transmit ring in device memory
#define ENA_HEADER 96 // of it are for the start of the packet

// Registers and memory of the rings, from ena.c.
struct ena_ring {
    uintptr_t entries, results;      // descriptors in RAM and where completions go
    volatile uint32_t *bell, *unmask; // unmask is that of the completions
    unsigned size;
    volatile uint64_t *memory; // of the device, for transmitting, or NULL
    unsigned burst;            // most entries before it wants to know, or 0
};
bool ena_start(struct ena_ring *tx, struct ena_ring *rx); // also starts it again
bool ena_watch(void); // look for events, false if it has to start again
void ena_probe(struct pci *, unsigned char *mac);
