// AArch64 stage 1 page descriptor fields.
// Shared by kernel and user translation tables. arch/common uses the pte_
// functions, TABLE, ADDR, USER, AF and the software bits.
#pragma once
#define TABLE 3UL
#define NC (2UL << 2)
#define NORMAL (1UL << 2)
#define RO (1UL << 7)
#define INNER (3UL << 8)
#define AF (1UL << 10)
#define PXN (1UL << 53)
#define UXN (1UL << 54)
#define ADDR 0x0000fffffffff000UL
#define USER (1UL << 6)
#define NG (1UL << 11)
// Software bits of private copy-on-write and shared leaves.
#define COW (1UL << 55)
#define SHARED (1UL << 56)
#define FILEPG (1UL << 57) // the file's own frame, a fault can restore it
#define HOT (1UL << 58) // written again after a fork, so the next one copies it
#define GUARD (1UL << 59) // write-protected by userfaultfd, always with RO
#define TABLE_ALL (0xffUL << 51 | 0x3fcUL) // every table_part
static inline bool is_block(uint64_t e) { return (e & 3) == 1; }
static inline bool pte_page(uint64_t e) { return (e & TABLE) == TABLE; }
static inline uint64_t pte_block(uint64_t leaf) { return leaf & ~2UL; }
static inline uint64_t pte_unblock(uint64_t block) { return block | TABLE; }
static inline uint64_t pte_seal(uint64_t e) { return e | RO; } // no stores
static inline uint64_t pte_open(uint64_t e) { return e & ~RO; }
static inline bool pte_sealed(uint64_t e) { return e & RO; }
static inline bool pte_exec(uint64_t e) { return !(e & UXN); }
// Protection bits as in mmap. PROT_NONE keeps the page but grants no access.
static inline uint64_t pte_leaf(uintptr_t pa, unsigned prot, bool uncached)
{
    return pa | TABLE | NG | AF | INNER | (uncached ? NC : NORMAL) | PXN | (prot & 3 ? USER : 0) |
           (prot & 2 ? 0 : RO) | (prot & 4 ? 0 : UXN);
}

// A table descriptor notes in bits that hardware ignores which sixteenths of
// the table were ever used. Tables are mostly empty and fork, exec and exit
// look through all of them.
static inline uint64_t table_part(size_t index)
{
    return index < 256 ? 1UL << (51 + index / 32) : 1UL << (index / 32 - 6);
}

static inline unsigned table_parts(uint64_t descriptor)
{
    return (descriptor >> 51 & 0xff) | (descriptor << 6 & 0xff00);
}
