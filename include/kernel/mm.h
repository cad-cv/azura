// EL1 direct map, temporary mappings and the allocators.
// Page allocations return physical addresses. kmalloc returns kernel pointers.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <arch/layout.h>

#define PAGE_SIZE 4096UL
#define HUGE_SIZE (2UL << 20)
#define RAM_END ram_end // set once by ram_detect
extern uintptr_t ram_end;
void ram_detect(void);
extern size_t ram_size; // without the holes that page_hole knows about
size_t page_tables(size_t pages);  // bytes that page_setup needs for so much RAM
void page_setup(uintptr_t tables); // from ram_detect, zero below RAM_LIMIT
void page_hole(uintptr_t from, uintptr_t to); // after that, before the first allocation
bool ram_present(uintptr_t pa);
void mmu_map_ram(void);
bool map_combining(uintptr_t pa, size_t size); // false: no such mapping, use map_device

static inline void *direct(uintptr_t pa)
{
    return (void *)(KBASE + pa);
}

static inline uintptr_t physical(const void *ptr)
{
    return (uintptr_t)ptr & ~KBASE;
}

void clean_code(uintptr_t pa);
void publish_code(void);
bool map_page(uintptr_t va, uintptr_t pa, bool writable);
bool unmap_page(uintptr_t va);
uintptr_t translate(uintptr_t va);
size_t free_page_count(void);
bool pages_plenty(size_t count); // free_page_count() >= count
uintptr_t alloc_frames(size_t count, size_t alignment);
void framebuffer_nc(uintptr_t);
#define RAMFB_SIZE (3UL << 20)
#define FB_SIZE fb_size
extern uintptr_t fb_base;
extern size_t fb_size;
extern bool fb_uncached; // ramfb scans RAM behind the caches
uintptr_t alloc_pages(size_t count);
bool free_pages(uintptr_t pa, size_t count);
void page_put(uintptr_t pa);
void page_get(uintptr_t pa);
void page_share(uintptr_t pa); // the same for private memory of the caller
unsigned page_refs(uintptr_t pa);
bool page_plain(uintptr_t pa);
// 512 aligned frames that can also be released one by one.
uintptr_t huge_alloc(void);
void huge_get(uintptr_t pa);
void huge_put(uintptr_t pa);
bool huge_sole(uintptr_t pa); // no frame has a second owner
void page_cached(uintptr_t pa, bool cached);
void page_zero(void *);
void page_copy(void *, const void *);
extern char zero_page[];
void *kmalloc(size_t size);
void kfree(void *ptr);
void heap_flush(void);

#ifdef CONFIG_KTEST
size_t heap_usage(void);
size_t heap_pages(void);
size_t heap_objects(void);
#endif
