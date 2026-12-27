// x86_64 page table entries. arch/common uses the pte_ functions, TABLE, ADDR,
// USER, AF and the software bits.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define PRESENT 1UL
#define WRITABLE 2UL
#define USER 4UL
#define UNCACHED (3UL << 3) // PWT and PCD
#define COMBINING (1UL << 12) // PAT entry 4 in a block, see mmu_detach
#define AF (1UL << 5) // accessed, set by the CPU
#define DIRTY (1UL << 6) // always set in leaves, nobody looks at it
#define BLOCK_LEAF (1UL << 7) // PS
#define GLOBAL (1UL << 8)
#define NX (1UL << 63)
#define TABLE (PRESENT | WRITABLE | USER) // the leaves decide
#define ADDR 0x0000fffffffff000UL
// Software bits of private copy-on-write and shared leaves.
#define COW (1UL << 55)
#define SHARED (1UL << 56)
#define FILEPG (1UL << 57) // the file's own frame, a fault can restore it
#define HOT (1UL << 58) // written again after a fork, so the next one copies it
#define GUARD (1UL << 59) // write-protected by userfaultfd, always sealed
#define TABLE_ALL (0x7ffUL << 52 | 0xf40UL) // every table_part
static inline bool is_block(uint64_t e) { return (e & (PRESENT | BLOCK_LEAF)) == (PRESENT | BLOCK_LEAF); }
static inline bool pte_page(uint64_t e) { return e & PRESENT; }
static inline uint64_t pte_block(uint64_t leaf) { return leaf | BLOCK_LEAF; }
static inline uint64_t pte_unblock(uint64_t block) { return block & ~BLOCK_LEAF; }
static inline uint64_t pte_seal(uint64_t e) { return e & ~WRITABLE; } // no stores
static inline uint64_t pte_open(uint64_t e) { return e | WRITABLE; }
static inline bool pte_sealed(uint64_t e) { return !(e & WRITABLE); }
static inline bool pte_exec(uint64_t e) { return !(e & NX); }
// Protection bits as in mmap. PROT_NONE keeps the page but grants no access.
static inline uint64_t pte_leaf(uintptr_t pa, unsigned prot, bool uncached)
{
    return pa | PRESENT | AF | DIRTY | (uncached ? UNCACHED : 0) | (prot & 3 ? USER : 0) |
           (prot & 2 ? WRITABLE : 0) | (prot & 4 ? 0 : NX);
}

// A table descriptor notes in bits that hardware ignores which sixteenths of
// the table were ever used. Tables are mostly empty and fork, exec and exit
// look through all of them. The bits are 52 to 62, 8 to 11 and 6.
static inline uint64_t table_part(size_t index)
{
    unsigned n = index / 32;
    return n < 11 ? 1UL << (52 + n) : n < 15 ? 1UL << (n - 3) : 1UL << 6;
}

static inline unsigned table_parts(uint64_t descriptor)
{
    return (descriptor >> 52 & 0x7ff) | (descriptor << 3 & 0x7800) | (descriptor << 9 & 0x8000);
}
