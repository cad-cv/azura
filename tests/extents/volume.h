// Host stand-ins for the block cache and the journal, on an image file. Shared
// by tests/extents/volume.c and fuzz.c, which run the real ext4 tree code.
#pragma once
#include "ext4_tree.h"
#define free_blocks ext_spare.blocks
#define free_inodes ext_spare.inodes

// Kernel headers and those of the C library do not mix.
int printf(const char *, ...);
int snprintf(char *, size_t, const char *, ...);
void *calloc(size_t, size_t);
void *realloc(void *, size_t);
void free(void *);
void qsort(void *, size_t, size_t, int (*)(const void *, const void *));
_Noreturn void abort(void);
_Noreturn void exit(int);
long atol(const char *);

extern size_t step, holds; // operations so far, calls of block_hold
extern unsigned held_pages, budget; // budget: changes before journal_spent
extern void (*on_sleep)(void); // a reader may run here
extern bool all_logged; // a directory: its blocks need revoke records like nodes

#define CHECK(x, ...) do { if (!(x)) { \
  printf("step %lu, %s:%d: %s: ", step, __FILE__, __LINE__, #x); printf(__VA_ARGS__); printf("\n"); \
  describe(); exit(1); } } while (0)
void describe(void);

void volume_open(const char *image);
void volume_close(void);              // write everything back
const byte *peek(size_t block);       // contents without holding it
bool taken(size_t block);             // according to the bitmap
void volume_quiet(void);              // after an operation: all logged, nothing held
void volume_commit(void);             // freed blocks may be used again
size_t volume_waiting(void);          // blocks that wait for that
size_t volume_audit(void);            // compare bitmaps with all counters
