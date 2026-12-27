// Who waits for the kernel lock and who holds it, in /proc/lockstat. Built with
// make LOCKSTAT=1 only, see docs/BENCH.md. Keys are system calls below 512,
// 512 plus the exception class, then LOCK_IRQ and LOCK_IDLE.
#pragma once
#include <stdint.h>
#include <stdbool.h>

enum { LOCK_IRQ = 576, LOCK_IDLE, LOCK_KEYS };
struct cpu;
struct frame;
#ifdef CONFIG_LOCKSTAT
void lockstat_key(struct cpu *, uint64_t kind, const struct frame *);
void lockstat_taken(struct cpu *, uint64_t start, bool waited);
void lockstat_dropped(struct cpu *);
bool lockstat_line(unsigned key, uint64_t v[4]); // count, waited, wait ns, hold ns
#else
static inline void lockstat_key(struct cpu *c, uint64_t kind, const struct frame *f) { (void)c, (void)kind, (void)f; }
static inline void lockstat_taken(struct cpu *c, uint64_t start, bool waited) { (void)c, (void)start, (void)waited; }
static inline void lockstat_dropped(struct cpu *c) { (void)c; }
#endif
