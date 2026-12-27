// io_uring provided buffers: OP_PROVIDE and OP_REMOVE, rings in user and in
// kernel memory, incremental use, and messages received into them.
#include "uring.h"
#include <sys/socket.h>
#define P(x) ((uint64_t)(uintptr_t)(x))
struct buf { uint64_t addr; uint32_t len; uint16_t bid, tail; };
struct reg { uint64_t addr; uint32_t entries; uint16_t id, flags; uint64_t resv[3]; };
static char pool[16][256];
static struct cqe last;

static int go(struct ring *r, struct sqe s)
{
    s.data = 7;
    push(r, s);
    int n = enter(r, 1, 1);
    last = pop(r);
    return n != 1 ? -8888 : last.data != 7 ? -7777 : last.res;
}

static void add(struct buf *b, unsigned mask, void *p, unsigned len, unsigned bid)
{
    uint16_t tail = b[0].tail;
    struct buf *e = &b[tail & mask];
    e->addr = P(p), e->len = len, e->bid = bid;
    __atomic_store_n(&b[0].tail, tail + 1, __ATOMIC_RELEASE);
}

static int legacy(struct ring *r)
{
    int p[2];
    CHECK(!pipe(p));
    struct sqe rd = {.op = 22, .flags = SELECT, .fd = p[0], .buf = 5};
    CHECK(go(r, rd) == -ENOBUFS);
    CHECK(go(r, (struct sqe){.op = 31, .fd = 4, .addr = P(pool), .len = 256, .off = 10, .buf = 5}) == 0);
    CHECK(go(r, (struct sqe){.op = 31, .fd = 0, .addr = P(pool), .len = 256, .buf = 5}) == -E2BIG);
    CHECK(go(r, (struct sqe){.op = 31, .fd = 4, .addr = P(pool), .len = 256, .off = 65533, .buf = 5}) == -EINVAL);
    CHECK(go(r, (struct sqe){.op = 32, .fd = 1, .buf = 6}) == -ENOENT);
    CHECK(go(r, (struct sqe){.op = 23, .flags = SELECT, .fd = p[1], .buf = 5}) == -EOPNOTSUPP);
    CHECK(write(p[1], "first", 5) == 5 && go(r, rd) == 5);
    CHECK(last.flags == (1 | 10 << 16) && !memcmp(pool[0], "first", 5));
    rd.len = 2; // the length limits what a buffer takes
    CHECK(write(p[1], "abc", 3) == 3 && go(r, rd) == 2 && last.flags == (1 | 11 << 16));
    struct iovec v = {NULL, 100};
    CHECK(go(r, (struct sqe){.op = 1, .flags = SELECT, .fd = p[0], .addr = P(&v), .len = 1, .buf = 5}) == 1);
    CHECK(last.flags == (1 | 12 << 16) && pool[2][0] == 'c');
    // A waiting request takes its buffer only when data arrives.
    rd.len = 0, rd.data = 1;
    push(r, rd);
    CHECK(enter(r, 1, 0) == 1 && !ready(r));
    CHECK(go(r, (struct sqe){.op = 32, .fd = 9, .buf = 5}) == 1);
    CHECK(go(r, (struct sqe){.op = 31, .fd = 1, .addr = P(pool[9]), .len = 256, .off = 99, .buf = 5}) == 0);
    CHECK(write(p[1], "late", 4) == 4 && !enter(r, 0, 1));
    last = pop(r);
    CHECK(last.res == 4 && last.flags == (1 | 99 << 16) && !memcmp(pool[9], "late", 4));
    CHECK(go(r, rd) == -ENOBUFS);
    close(p[0]); close(p[1]);
    return 0;
}

static int ring(struct ring *r, bool mapped)
{
    int p[2];
    struct reg reg = {.entries = 8, .id = 3, .flags = mapped};
    struct buf *b = mapped ? NULL : mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    reg.addr = P(b);
    CHECK(!pipe(p) && !syscall(427, r->fd, 22, &reg, 1));
    CHECK(syscall(427, r->fd, 22, &reg, 1) < 0 && errno == EEXIST);
    if (mapped)
        b = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, r->fd, 0x80000000ul | 3 << 16);
    CHECK(b != MAP_FAILED);
    struct sqe rd = {.op = 22, .flags = SELECT, .fd = p[0], .buf = 3};
    CHECK(go(r, rd) == -ENOBUFS);
    CHECK(go(r, (struct sqe){.op = 31, .fd = 1, .addr = P(pool), .len = 9, .buf = 3}) == -EINVAL);
    CHECK(go(r, (struct sqe){.op = 32, .fd = 1, .buf = 3}) == -EINVAL);
    for (unsigned i = 0; i < 40; i++) {
        add(b, 7, pool[i % 16], 256, i + 100);
        CHECK(write(p[1], &i, 4) == 4 && go(r, rd) == 4 && last.flags == (1 | (i + 100) << 16));
        CHECK(!memcmp(pool[i % 16], &i, 4));
    }
    struct { unsigned id, head, resv[8]; } status = {.id = 3};
    CHECK(!syscall(427, r->fd, 26, &status, 1) && status.head == 40);
    CHECK(go(r, rd) == -ENOBUFS);
    reg.flags = 0;
    CHECK(!syscall(427, r->fd, 23, &reg, 1) && syscall(427, r->fd, 23, &reg, 1) < 0 && errno == ENOENT);
    CHECK(go(r, rd) == -ENOBUFS);
    CHECK(!munmap(b, 4096));
    reg.entries = 7;
    CHECK(syscall(427, r->fd, 22, &reg, 1) < 0 && errno == (mapped ? EFAULT : EINVAL));
    close(p[0]); close(p[1]);
    return 0;
}

static int pieces(struct ring *r)
{
    int p[2];
    struct buf *b = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    struct reg reg = {.addr = P(b), .entries = 4, .id = 4, .flags = 2};
    CHECK(!pipe(p) && !syscall(427, r->fd, 22, &reg, 1));
    add(b, 3, pool[0], 10, 1);
    add(b, 3, pool[1], 10, 2);
    struct sqe rd = {.op = 22, .flags = SELECT, .fd = p[0], .buf = 4};
    CHECK(write(p[1], "abcd", 4) == 4 && go(r, rd) == 4 && last.flags == (1 | 16 | 1 << 16));
    CHECK(write(p[1], "efghijkl", 8) == 8 && go(r, rd) == 6 && last.flags == (1 | 1 << 16));
    CHECK(!memcmp(pool[0], "abcdefghij", 10));
    CHECK(go(r, rd) == 2 && last.flags == (1 | 16 | 2 << 16));
    CHECK(!syscall(427, r->fd, 23, &(struct reg){.id = 4}, 1) && !munmap(b, 4096));
    close(p[0]); close(p[1]);
    return 0;
}

static int sockets(struct ring *r)
{
    int s[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, s));
    CHECK(go(r, (struct sqe){.op = 31, .fd = 3, .addr = P(pool), .len = 256, .buf = 8}) == 0);
    push(r, (struct sqe){.op = 27, .flags = SELECT, .fd = s[0], .buf = 8, .data = 7});
    CHECK(enter(r, 1, 0) == 1 && !ready(r) && send(s[1], "hello", 5, 0) == 5 && !enter(r, 0, 1));
    last = pop(r);
    CHECK(last.res == 5 && last.flags == 1 && !memcmp(pool[0], "hello", 5));
    char control[64];
    pool[15][0] = 0;
    struct iovec v = {pool[15], 3};
    struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof control, .msg_flags = -1};
    CHECK(send(s[1], "world", 5, 0) == 5);
    CHECK(go(r, (struct sqe){.op = 10, .flags = SELECT, .fd = s[0], .addr = P(&m), .len = 1, .buf = 8}) == 3);
    CHECK(last.flags == (1 | 4 | 1 << 16) && !memcmp(pool[1], "wor", 3));
    CHECK(m.msg_iov == &v && v.iov_len == 3 && !m.msg_controllen && !m.msg_flags && !pool[15][0]);
    CHECK(!close(s[1]));
    CHECK(go(r, (struct sqe){.op = 27, .flags = SELECT, .fd = s[0], .buf = 8}) == 2);
    // The end of the stream leaves the buffer alone.
    CHECK(go(r, (struct sqe){.op = 32, .fd = 1, .buf = 8}) == 0);
    CHECK(go(r, (struct sqe){.op = 31, .fd = 1, .addr = P(pool), .len = 256, .buf = 8}) == 0);
    CHECK(go(r, (struct sqe){.op = 27, .flags = SELECT, .fd = s[0], .buf = 8}) == 0 && !last.flags);
    CHECK(go(r, (struct sqe){.op = 32, .fd = 1, .buf = 8}) == 1);
    close(s[0]);
    return 0;
}

int main(void)
{
    struct ring r;
    long before = 0;
    for (int i = 0; i < 2; i++) {
        memset(pool, 0, sizeof pool);
        CHECK(!ring_open(&r, 8, 0, 0));
        CHECK(!legacy(&r) && !ring(&r, false) && !ring(&r, true) && !pieces(&r) && !sockets(&r));
        ring_close(&r);
        if (!i)
            before = syscall(10000);
    }
    CHECK(syscall(10000) == before);
    puts("uring_buffers ok");
    return 0;
}
