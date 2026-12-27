// Two levels of page pointers, 1 GiB per page of the first. resize sizes the
// first level only, chunk_fill allocates the rest on the first write, so that
// holes cost nothing.
#include <kernel/disk.h>
#include <kernel/vfs.h>
#include <kernel/fast.h>
#define FAN (PAGE_SIZE / sizeof(char *))
// Pages of the first level: files may be 16 times as large as the RAM, if sparse.
#define MAX_TOP (ram_size >> 26 > 8 ? ram_size >> 26 : 8UL)

// Contiguous, but freed page by page.
static void *blank(size_t count)
{
    uintptr_t pa = alloc_frames(count, 1);
    return pa ? memset(direct(pa), 0, count * PAGE_SIZE) : NULL;
}

// NULL inside of holes that have no second level either.
static char **slot(struct inode *n, size_t pos)
{
    size_t i = pos / PAGE_SIZE;
    char **leaf = n->pages[i / FAN];
    return leaf ? &leaf[i % FAN] : NULL;
}

// Holes read as zeroes. Never write through this.
const char *chunk(struct inode *n, size_t pos)
{
    char **p = slot(n, pos);
    return (p && *p ? *p : zero_page) + pos % PAGE_SIZE;
}

bool chunk_present(struct inode *n, size_t pos)
{
    char **p = slot(n, pos);
    return p && *p;
}

long cached_pages;

// NULL means out of memory. Mappings of the hole must see the new page.
char *chunk_fill(struct inode *n, size_t pos)
{
    char ***leaf = &n->pages[pos / PAGE_SIZE / FAN];
    if (!*leaf && !(*leaf = blank(1)))
        return NULL;
    char **p = slot(n, pos);
    if (!*p) {
        uintptr_t pa = alloc_pages(1);
        if (!pa)
            return NULL;
        page_zero(direct(pa));
        *p = direct(pa);
        cached_pages++;
        region_zap(n, pos / PAGE_SIZE, pos / PAGE_SIZE + 1, false);
    }
    return *p + pos % PAGE_SIZE;
}

// Turn whole pages back into holes.
void chunk_punch(struct inode *n, size_t lo, size_t hi)
{
    if (hi > n->size)
        hi = (n->size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (lo >= hi)
        return;
    region_zap(n, lo / PAGE_SIZE, hi / PAGE_SIZE, false);
    for (; lo < hi; lo += PAGE_SIZE) {
        char **p = slot(n, lo);
        if (!p)
            lo |= (FAN - 1) * PAGE_SIZE; // the end of this part
        else if (*p) {
            free_pages(physical(*p), 1);
            cached_pages--;
            *p = NULL;
        }
    }
}

int inode_copy(struct inode *n, size_t pos, void *buf, size_t len, bool write)
{
    if (n->ext)
        return write ? -EROFS : ext_copy(n, pos, buf, len);
    while (len) {
        size_t count = PAGE_SIZE - pos % PAGE_SIZE;
        if (count > len)
            count = len;
        if (write) {
            char *p = chunk_fill(n, pos);
            if (!p)
                return -ENOSPC;
            memcpy(p, buf, count);
        } else
            memcpy(buf, chunk(n, pos), count);
        pos += count;
        buf = (char *)buf + count;
        len -= count;
    }
    return 0;
}

bool inode_peek(struct inode *n, size_t pos, void *buf, size_t len)
{
    return n->ext ? disk_peek(n, pos, buf, len) : !inode_copy(n, pos, buf, len, false);
}

bool chunk_read_fast(struct space *s, struct inode *n, uintptr_t va, size_t len, size_t pos)
{
    while (len) {
        size_t count = PAGE_SIZE - pos % PAGE_SIZE;
        if (count > len)
            count = len;
        if (!user_fast(s, va, (void *)chunk(n, pos), count, true))
            return false;
        pos += count;
        va += count;
        len -= count;
    }
    return true;
}

#define LEAVES(pages) (((pages) + FAN - 1) / FAN)
#define TOPS(pages) (((pages) + FAN * FAN - 1) / (FAN * FAN))

// Release data and index pages from keep on.
static void trim(struct inode *n, size_t have, size_t keep)
{
    for (size_t i = keep; i < have; i++) {
        char **leaf = n->pages[i / FAN];
        if (!leaf)
            i |= FAN - 1;
        else if (leaf[i % FAN]) {
            free_pages(physical(leaf[i % FAN]), 1);
            leaf[i % FAN] = NULL;
            cached_pages--;
        }
    }
    for (size_t i = LEAVES(keep); i < LEAVES(have); i++)
        if (n->pages[i]) {
            free_pages(physical(n->pages[i]), 1);
            n->pages[i] = NULL;
        }
    for (size_t i = TOPS(keep); i < TOPS(have); i++)
        free_pages(physical(n->pages) + i * PAGE_SIZE, 1);
    if (!keep)
        n->pages = NULL;
}

// The first level is contiguous, so move it when a file outgrows it.
static bool extend(struct inode *n, size_t old, size_t end)
{
    size_t have = TOPS(old), want = TOPS(end);
    if (have == want)
        return true;
    char ***top = blank(want);
    if (!top)
        return false;
    for (size_t i = 0; i < have; i++) {
        memcpy((char *)top + i * PAGE_SIZE, (char *)n->pages + i * PAGE_SIZE, PAGE_SIZE);
        free_pages(physical(n->pages) + i * PAGE_SIZE, 1);
    }
    n->pages = top;
    return true;
}

int resize(struct inode *n, size_t size)
{
    if (n->ext)
        return ext_resize(n, size);
    if (size > MAX_TOP * FAN * FAN * PAGE_SIZE)
        return -EFBIG;
    size_t old = (n->size + PAGE_SIZE - 1) / PAGE_SIZE;
    size_t end = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    if (n->sb && n->sb->kind == TMPFS && end + n->sb->used > (n->sb->limit ? n->sb->limit : TMPFS_PAGES) + old)
        return -ENOSPC;
    if (end > old && !extend(n, old, end))
        return -ENOSPC;
    // Shared stores into the old partial tail must not extend the file.
    size_t tail = size < n->size ? size : n->size;
    size_t stop = size < n->size || size > old * PAGE_SIZE ? PAGE_SIZE : size - (tail & ~(PAGE_SIZE - 1));
    if (tail % PAGE_SIZE && chunk_present(n, tail))
        memset(chunk_fill(n, tail), 0, stop - tail % PAGE_SIZE);
    if (end < old) {
        region_zap(n, end, SIZE_MAX, true);
        trim(n, old, end);
    }
    if (n->sb && n->sb->kind == TMPFS)
        n->sb->used = n->sb->used - old + end;
    n->size = size;
    stamp(n, MODIFY | CHANGE);
    return 0;
}
