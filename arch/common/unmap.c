// Release user translations and frames.
#include <kernel/user.h>
#include <kernel/smp.h>
#include <kernel/swap.h>
#include <kernel/uffd.h>
#include "tables.h"

static void put(uint64_t e)
{
    if (__builtin_expect(e & 1, 1))
        page_put(e & ADDR);
    else
        swap_put(e);
}

static void release_tree(uint64_t descriptor, unsigned levels)
{
    uint64_t *table = direct(descriptor & ADDR);
    if (levels == 1) {
        for (unsigned parts = table_parts(descriptor); parts; parts &= parts - 1) {
            uint64_t *p = table + 32 * __builtin_ctz(parts);
            for (uint64_t *end = p + 32; p < end; p++)
                if (*p & 1)
                    page_put(*p & ADDR);
                else if (*p)
                    swap_put(*p);
        }
    } else
        TABLE_EACH(p, table, descriptor)
            is_block(*p) ? huge_put(*p & ADDR) : release_tree(*p, levels - 1);
    page_put(descriptor & ADDR);
}

bool space_plain(void)
{
    return !swap_active && !uffd_used;
}

void space_free(struct space *s)
{
    if (uffd_used)
        uffd_gone(s->root);
    region_free(s);
    if (s->snapshot && !__atomic_sub_fetch(&s->snapshot->refs, 1, __ATOMIC_ACQ_REL)) {
        struct arg_page *page = s->snapshot->first;
        while (page) {
            struct arg_page *next = page->next;
            free_pages(physical(page), 1);
            page = next;
        }
        kfree(s->snapshot);
    }
    if (s->root) {
        cpu_forget(s->root);
        TABLE_EACH(p, (uint64_t *)direct(s->root), s->parts)
            release_tree(*p, 2);
        while (s->blocks)
            block_drop(s);
        user_root_free(s);
    }
    *s = (struct space){0};
}

// Drop child tables with their last mapping. The root stays installed
// until space_free, including when this unmap covers the whole space.
static bool remove_range(struct space *s, size_t *removed, uint64_t parent, unsigned shift, uintptr_t start,
                         uintptr_t end)
{
    uint64_t *table = direct(parent & ADDR);
    uintptr_t span = 1UL << shift;
    while (start < end) {
        unsigned index = (start >> shift) & 511;
        uintptr_t next = (start | (span - 1)) + 1;
        if (next > end)
            next = end;
        if (table[index]) {
            uint64_t e = table[index];
            if (shift == 21 && is_block(e)) {
                if (next - start == HUGE_SIZE) {
                    table[index] = 0;
                    *removed += 512;
                    huge_put(e & ADDR);
                    block_drop(s);
                    start = next;
                    continue;
                }
                block_split(s, &table[index], start);
                e = table[index];
            }
            if (shift == 12 || remove_range(s, removed, table[index], shift - 9, start, next)) {
                table[index] = 0;
                *removed += shift == 12;
                put(e);
            }
        }
        start = next;
    }
    TABLE_EACH(p, table, parent)
        return false;
    return true;
}

size_t user_remove(struct space *s, uintptr_t start, uintptr_t end)
{
    size_t removed = 0;
    if (s->root && end <= USER_TOP) {
        cpu_quiesce_range(s->root, start, end);
        mm_changed(s->root, start, end, 0);
        user_forget(s);
        remove_range(s, &removed, s->root | s->parts, 30, start, end);
    }
    return removed;
}
