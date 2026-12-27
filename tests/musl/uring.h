// Minimal raw io_uring client for the uring tests.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

struct sqe {
    uint8_t op, flags; uint16_t ioprio; int fd; uint64_t off, addr; uint32_t len, opflags;
    uint64_t data; uint16_t buf, personality; uint32_t file; uint64_t addr3, pad;
};
struct cqe { uint64_t data; int res; unsigned flags; };
struct params { unsigned sq, cq, flags, cpu, idle, features, wq, resv[3];
                struct { unsigned head, tail, mask, entries, w4, w5, w6, w7; uint64_t user; } so, co; };
struct ring { int fd; struct params p; char *mem; struct sqe *sqes; };
enum { FIXED = 1, DRAIN = 2, LINK = 4, HARD = 8, ASYNC = 16, SELECT = 32, SKIP = 64 };
#define NAME_(x) #x
#define NAME(x) NAME_(x)
#define CHECK(x) do { if (!(x)) { printf("%s line %d errno %d\n", __FILE__, __LINE__, errno); return 1; } } while (0)
#define WORD(r, at) ((unsigned *)((r)->mem + (at)))

static unsigned ring_idle; // sq_thread_idle in ms
static int ring_open(struct ring *r, unsigned entries, unsigned flags, unsigned cq)
{
    memset(r, 0, sizeof *r);
    r->p.flags = flags;
    r->p.cq = cq;
    r->p.idle = ring_idle;
    r->fd = syscall(425, entries, &r->p);
    if (r->fd < 0)
        return -errno;
    size_t size = r->p.co.w5 + r->p.cq * sizeof(struct cqe) + r->p.sq * 4;
    r->mem = mmap(0, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, r->fd, 0);
    r->sqes = mmap(0, r->p.sq * sizeof(struct sqe), PROT_READ | PROT_WRITE, MAP_SHARED, r->fd, 0x10000000);
    return r->mem == MAP_FAILED || r->sqes == MAP_FAILED ? -1 : 0;
}

static __attribute__((unused)) void ring_close(struct ring *r)
{
    munmap(r->mem, r->p.co.w5 + r->p.cq * sizeof(struct cqe) + r->p.sq * 4);
    munmap(r->sqes, r->p.sq * sizeof(struct sqe));
    close(r->fd);
}

static void push(struct ring *r, struct sqe s)
{
    unsigned tail = *WORD(r, r->p.so.tail), i = tail & (r->p.sq - 1);
    r->sqes[i] = s;
    if (r->p.so.w6)
        WORD(r, r->p.so.w6)[i] = i;
    __atomic_store_n(WORD(r, r->p.so.tail), tail + 1, __ATOMIC_RELEASE);
}

static int enter(struct ring *r, unsigned n, unsigned least)
{
    int res = syscall(426, r->fd, n, least, least ? 1 : 0, NULL, 0);
    return res < 0 ? -errno : res;
}

static unsigned ready(struct ring *r)
{
    return __atomic_load_n(WORD(r, r->p.co.tail), __ATOMIC_ACQUIRE) - *WORD(r, r->p.co.head);
}

static struct cqe pop(struct ring *r)
{
    unsigned head = *WORD(r, r->p.co.head);
    if (!ready(r))
        return (struct cqe){~0ull, -9999, 0};
    struct cqe c = ((struct cqe *)(r->mem + r->p.co.w5))[head & (r->p.cq - 1)];
    __atomic_store_n(WORD(r, r->p.co.head), head + 1, __ATOMIC_RELEASE);
    return c;
}

// Submit one request, wait for it and return its result.
static __attribute__((unused)) int one(struct ring *r, struct sqe s)
{
    s.data = 0x1111;
    push(r, s);
    int n = enter(r, 1, 1);
    struct cqe c = pop(r);
    return n != 1 ? -8888 : c.data != 0x1111 ? -7777 : c.res;
}
