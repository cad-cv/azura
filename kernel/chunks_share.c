// chunk_write_shared: write to a file in memory under a share of the kernel
// lock, and chunk_free_shared for its end. Pages and parts of the index appear with a release store, for readers
// without a lock.
#include <kernel/boot.h>
#include <kernel/fast.h>
#include <kernel/smp.h>
#include <kernel/share_file.h>
#include "ext4_share.h"
#define FAN (PAGE_SIZE / sizeof(char *))

static bool reserve(struct superblock *sb, size_t count)
{
    size_t limit = sb->limit ? sb->limit : TMPFS_PAGES, used = __atomic_load_n(&sb->used, __ATOMIC_RELAXED);
    do {
        if (count && used + count > limit)
            return false;
    } while (count &&
             !__atomic_compare_exchange_n(&sb->used, &used, used + count, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    return true;
}

// Parts of the index that stay behind without pages do no harm.
static bool index_page(void *place)
{
    void **p = place;
    if (*p)
        return true;
    uintptr_t pa = alloc_pages(1);
    if (pa)
        __atomic_store_n(p, memset(direct(pa), 0, PAGE_SIZE), __ATOMIC_RELEASE);
    return pa;
}

bool chunk_write_shared(struct inode *n, struct space *s, uintptr_t from, size_t len, size_t pos)
{
    size_t first = pos / PAGE_SIZE, end = (pos + len - 1) / PAGE_SIZE + 1, old = (n->size + PAGE_SIZE - 1) / PAGE_SIZE;
    char *page[SHARE_PAGES] = {0};
    unsigned count = end - first, fresh = 0;
    size_t more = end > old ? end - old : 0;
    // One page of the first level is enough for a GiB. An empty file has none.
    if (end > FAN * FAN || (old && !n->pages) || (!old && n->pages))
        return false;
    for (size_t i = first; i < end; i++) {
        char **leaf = old ? n->pages[i / FAN] : NULL;
        page[i - first] = leaf ? leaf[i % FAN] : NULL;
        if (!page[i - first] && i < old)
            return false; // a hole, another CPU may just be mapping the zero page there
    }
    if (!reserve(n->sb, more))
        return false;
    bool ok = true;
    for (unsigned i = 0; ok && i < count; i++)
        if (!page[i]) {
            uintptr_t pa = alloc_pages(1);
            if ((ok = pa)) {
                page[i] = direct(pa);
                fresh |= 1u << i;
            }
        }
    char ***top = n->pages;
    if (ok && !top && (ok = index_page(&top)) && !index_page(&top[first / FAN])) {
        free_pages(physical(top), 1);
        ok = false;
    }
    for (size_t i = first / FAN; ok && old && i <= (end - 1) / FAN; i++)
        ok = index_page(&top[i]);
    if (!ok) {
        for (unsigned i = 0; i < count; i++)
            if (fresh & 1u << i)
                free_pages(physical(page[i]), 1);
        __atomic_fetch_sub(&n->sb->used, more, __ATOMIC_RELAXED);
        return false;
    }
    __atomic_store_n(&n->pages, top, __ATOMIC_RELEASE);
    // Readers must not see half of an overwrite, but need not wait for data
    // behind the end.
    bool over = pos < n->size;
    if (over)
        inode_edit(n);
    for (size_t i = 0, at = pos, done = 0; i < count; i++) {
        size_t off = at % PAGE_SIZE, part = PAGE_SIZE - off < len - done ? PAGE_SIZE - off : len - done;
        if (fresh & 1u << i) {
            memset(page[i], 0, off);
            memset(page[i] + off + part, 0, PAGE_SIZE - off - part);
        }
        if (!user_fast(s, from + done, page[i] + off, part, false))
            panic("user memory went away during a write");
        if (fresh & 1u << i)
            __atomic_store_n(&top[(first + i) / FAN][(first + i) % FAN], page[i], __ATOMIC_RELEASE);
        at += part;
        done += part;
    }
    if (fresh)
        __atomic_fetch_add(&cached_pages, __builtin_popcount(fresh), __ATOMIC_RELAXED);
    if (!over)
        inode_edit(n);
    if (pos + len > n->size) // readers look at the size first
        __atomic_store_n(&n->size, pos + len, __ATOMIC_RELEASE);
    stamp(n, MODIFY | CHANGE);
    inode_done(n);
    return true;
}

// Only the first page of the second level, which bounds the work.
bool chunk_free_shared(struct inode *n)
{
    size_t count = (n->size + PAGE_SIZE - 1) / PAGE_SIZE;
    if (count > FAN)
        return false;
    char **leaf = n->pages ? n->pages[0] : NULL;
    long freed = 0;
    for (size_t i = 0; leaf && i < count; i++)
        if (leaf[i]) {
            free_pages(physical(leaf[i]), 1);
            freed++;
        }
    if (leaf)
        free_pages(physical(leaf), 1);
    if (n->pages)
        free_pages(physical(n->pages), 1);
    n->pages = NULL;
    n->size = 0;
    __atomic_fetch_sub(&cached_pages, freed, __ATOMIC_RELAXED);
    __atomic_fetch_sub(&n->sb->used, count, __ATOMIC_RELAXED);
    return true;
}
