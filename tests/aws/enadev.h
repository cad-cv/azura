// Between enadev.c and ena_admin.c, the network card, and vfio.c, its connection to QEMU:
// registers and memory of the card, access to the memory of the guest.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/un.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
#define VECTORS 12
#define BAR0 0x2000
#define BAR2 0x200000
#define QUEUES 16
#define LLQ_ENTRY 128
#define SQ_DOORBELL 0x1000
#define CQ_UNMASK 0x1400
#define CQ_NODE 0x1800

// The card.
extern u8 config[4096], device_memory[BAR2];
extern u32 regs[64];
extern struct ring { unsigned head, tail, phase; } admin, async;
extern struct cq { bool used, interrupts; u32 vector, depth, index, size, phase; u64 base; } cqs[QUEUES];
extern struct sq { bool used, tx, llq; u32 depth, head, tail, cq, phase; u64 base; u32 memory; } sqs[QUEUES];
extern u32 groups;    // events that the driver wants
extern u64 stats[4];  // tx bytes and packets, rx bytes and packets
extern bool only_llq; // transmit queues lie in device memory
extern bool host_info;
void commands(unsigned tail); // work on the admin queue
void reset(void);
void store(u32 offset, u32 v); // the driver writes a register

// The connection.
extern int control;
void message(void); // answer one request
void interrupt(unsigned vector);
void forget_interrupts(void);
char *dma(u64 iova, u64 size);
struct sockaddr_un address(const char *path);
void die(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));

static inline u16 get16(const void *p) { u16 v; memcpy(&v, p, 2); return v; }
static inline u32 get32(const void *p) { u32 v; memcpy(&v, p, 4); return v; }
static inline u64 get64(const void *p) { u64 v; memcpy(&v, p, 8); return v; }
static inline void put16(void *p, u16 v) { memcpy(p, &v, 2); }
static inline void put32(void *p, u32 v) { memcpy(p, &v, 4); }
static inline void put64(void *p, u64 v) { memcpy(p, &v, 8); }
