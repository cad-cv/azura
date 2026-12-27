// Kernel access to cached blocks: block_hold, block_put, block_log,
// block_copy and block_peek for metadata, cache_code for program pages.
#include "journal.h"

unsigned char *block_hold(size_t block, bool blank)
{
    struct buffer *b;
    // The caller may change metadata, so let its last version reach home first.
    while (!buffer_get(NULL, block, &b, blank, 0) && b->ckpt && b->io)
        cache_wait(NULL);
    b = buffer_find(block);
    if (!b || b->failed)
        return NULL;
    page_get(physical(b->page));
    if (blank) {
        memset(b->page, 0, PAGE_SIZE);
        buffer_mark(b);
    }
    return (unsigned char *)b->page;
}

void block_put(unsigned char *page, bool dirty)
{
    char *base = (char *)((uintptr_t)page & ~(PAGE_SIZE - 1UL));
    struct buffer *b = dirty ? frame_owner(base) : NULL;
    if (b)
        buffer_mark(b);
    free_pages(physical(base), 1);
}

// Release a metadata block after changing it in the current transaction.
void block_log(unsigned char *page)
{
    char *base = (char *)((uintptr_t)page & ~(PAGE_SIZE - 1UL));
    journal_log(frame_owner(base));
    free_pages(physical(base), 1);
}

// Make a frame safe to execute. Remember that for cached files, which the
// next exec maps again. EL0 can change a writable mapping behind our back.
void cache_code(uintptr_t pa)
{
    struct buffer *b = frame_owner(direct(pa));
    if (b && b->coded)
        return;
    clean_code(pa);
    if (b)
        b->coded = !b->mapped;
}

int block_copy(size_t block, unsigned off, void *dst, size_t count, unsigned ahead)
{
    if (off >= PAGE_SIZE || count > PAGE_SIZE - off)
        return -EIO;
    struct buffer *b;
    int err = buffer_get(NULL, block, &b, false, ahead);
    if (!err)
        memcpy(dst, b->page + off, count);
    return err;
}
