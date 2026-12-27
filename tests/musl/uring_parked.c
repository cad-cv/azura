// Requests that wait for one file each: only the one whose file has an event
// may finish, in order, and pending ones must not make the others slower.
#include "uring.h"
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#define P(x) ((uint64_t)(uintptr_t)(x))
#define MANY 400
static int pipes[MANY][2];

static struct sqe watch(int fd, uint64_t data) { return (struct sqe){.op = 6, .fd = fd, .opflags = POLLIN, .data = data}; }

static int is(struct ring *r, uint64_t data, int res)
{
    if (!ready(r) && enter(r, 0, 1))
        return 0;
    struct cqe c = pop(r);
    if (c.data == data && c.res == res)
        return 1;
    printf("data %u res %d, not %u %d\n", (unsigned)c.data, c.res, (unsigned)data, res);
    return 0;
}

static int arm(struct ring *r, int from, int to)
{
    for (int i = from; i < to; i++) {
        push(r, watch(pipes[i][0], i));
        CHECK(enter(r, 1, 0) == 1);
    }
    return 0;
}

static int trip(struct ring *r, int i)
{
    char c = 1;
    CHECK(write(pipes[i][1], &c, 1) == 1 && is(r, i, POLLIN) && !ready(r));
    CHECK(read(pipes[i][0], &c, 1) == 1);
    push(r, watch(pipes[i][0], i));
    CHECK(enter(r, 1, 0) == 1 && !ready(r));
    return 0;
}

// Best of some rounds, in ns per event.
static long cost(struct ring *r)
{
    long best = 1L << 60;
    for (int round = 0; round < 8; round++) {
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        for (int i = 0; i < 40; i++)
            if (trip(r, i % 4))
                return -1;
        clock_gettime(CLOCK_MONOTONIC, &b);
        long ns = ((b.tv_sec - a.tv_sec) * 1000000000 + b.tv_nsec - a.tv_nsec) / 40;
        best = ns < best ? ns : best;
    }
    return best;
}

static int many(struct ring *r)
{
    for (int i = 0; i < MANY; i++)
        CHECK(!pipe(pipes[i]));
    CHECK(!arm(r, 0, 4));
    long few = cost(r);
    CHECK(few > 0 && !arm(r, 4, MANY));
    long all = cost(r);
    printf("%ld ns with 4 requests, %ld ns with %d\n", few, all, MANY);
    CHECK(all > 0 && all < 4 * few);
    for (int i = 0; i < MANY; i++)
        CHECK(!trip(r, i * 7 % MANY));
    // Events of several files before anyone looks, reported in that order.
    for (int i = 0; i < 5; i++)
        CHECK(write(pipes[MANY - 1 - i * 3][1], "x", 1) == 1);
    for (int i = 0; i < 5; i++)
        CHECK(is(r, MANY - 1 - i * 3, POLLIN));
    // One by file, one by name, then all of them.
    push(r, (struct sqe){.op = 14, .fd = pipes[9][0], .opflags = 2, .data = 1000});
    CHECK(enter(r, 1, 2) == 1 && is(r, 9, -ECANCELED) && is(r, 1000, 0));
    push(r, (struct sqe){.op = 14, .addr = 10, .data = 1000});
    CHECK(enter(r, 1, 2) == 1 && is(r, 10, -ECANCELED) && is(r, 1000, 0));
    push(r, (struct sqe){.op = 14, .addr = 10, .data = 1000});
    CHECK(enter(r, 1, 1) == 1 && is(r, 1000, -ENOENT));
    push(r, (struct sqe){.op = 14, .opflags = 4, .data = 1000});
    CHECK(enter(r, 1, MANY - 6) == 1 && ready(r) == MANY - 6);
    while (ready(r))
        pop(r);
    for (int i = 0; i < MANY; i++)
        CHECK(!close(pipes[i][0]) && !close(pipes[i][1]));
    return 0;
}

static int updates(struct ring *r)
{
    int p[2];
    CHECK(!pipe(p));
    push(r, (struct sqe){.op = 6, .fd = p[0], .opflags = POLLPRI, .data = 1});
    CHECK(enter(r, 1, 0) == 1 && write(p[1], "x", 1) == 1 && !enter(r, 0, 0) && !ready(r));
    push(r, (struct sqe){.op = 7, .addr = 1, .off = 2, .len = 4, .data = 3}); // a new name
    CHECK(enter(r, 1, 1) == 1 && is(r, 3, 0) && !ready(r));
    push(r, (struct sqe){.op = 7, .addr = 1, .len = 2, .opflags = POLLIN, .data = 3});
    CHECK(enter(r, 1, 1) == 1 && is(r, 3, -ENOENT));
    push(r, (struct sqe){.op = 7, .addr = 2, .len = 2, .opflags = POLLIN, .data = 3}); // it is readable
    CHECK(enter(r, 1, 2) == 1 && ready(r) == 2);
    struct cqe a = pop(r), b = pop(r);
    CHECK(a.data + b.data == 5 && a.res + b.res == POLLIN);
    return close(p[0]) | close(p[1]);
}

static int files(struct ring *r)
{
    char a[8] = "", b[8] = "";
    int s[2], ep = epoll_create1(0), t = timerfd_create(CLOCK_MONOTONIC, 0), e = eventfd(0, 0);
    uint64_t n = 0;
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, s) && ep >= 0 && t >= 0 && e >= 0);
    // Two readers of one socket take turns, as they came.
    push(r, (struct sqe){.op = 27, .fd = s[0], .addr = P(a), .len = 1, .data = 1});
    push(r, (struct sqe){.op = 22, .fd = s[0], .addr = P(b), .len = 1, .off = -1, .data = 2});
    CHECK(enter(r, 2, 0) == 2 && write(s[1], "1", 1) == 1 && is(r, 1, 1) && !ready(r));
    CHECK(write(s[1], "2", 1) == 1 && is(r, 2, 1) && *a == '1' && *b == '2');
    // A set, a timer, and a counter that a write in another process moves.
    struct epoll_event ev = {.events = EPOLLIN};
    CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, s[0], &ev));
    push(r, watch(ep, 3));
    push(r, watch(t, 4));
    push(r, (struct sqe){.op = 22, .fd = e, .addr = P(&n), .len = 8, .off = -1, .data = 5});
    CHECK(enter(r, 3, 0) == 3 && !ready(r) && write(s[1], "3", 1) == 1 && is(r, 3, POLLIN));
    CHECK(!timerfd_settime(t, 0, &(struct itimerspec){.it_value.tv_nsec = 5000000}, NULL) && is(r, 4, POLLIN));
    pid_t pid = fork();
    if (!pid)
        _exit(eventfd_write(e, 7));
    int status;
    CHECK(is(r, 5, 8) && n == 7 && waitpid(pid, &status, 0) == pid && !status);
    // The peer goes away, and so does a descriptor. The request keeps its file.
    push(r, (struct sqe){.op = 27, .fd = s[0], .addr = P(a), .len = 1, .data = 6});
    CHECK(read(s[0], a, 1) == 1 && enter(r, 1, 0) == 1 && !ready(r) && !close(s[0]) && !close(s[1]) && is(r, 6, 0));
    return close(ep) | close(t) | close(e);
}

// Completions signal an eventfd that a request of the same ring waits for,
// while a cancellation walks over the waiting requests.
static int woken(struct ring *r)
{
    int p[2], e = eventfd(0, EFD_NONBLOCK);
    uint64_t n;
    CHECK(!pipe(p) && e >= 0 && !syscall(427, r->fd, 4, &e, 1));
    push(r, watch(p[0], 1));
    push(r, watch(e, 2));
    push(r, watch(p[0], 3));
    CHECK(enter(r, 3, 0) == 3);
    push(r, (struct sqe){.op = 14, .opflags = 5, .data = 4});
    CHECK(enter(r, 1, 4) == 1);
    unsigned seen = 0;
    while (ready(r)) {
        struct cqe c = pop(r);
        CHECK(c.data == 4 ? c.res == 3 : c.res == -ECANCELED);
        seen |= 1 << c.data;
    }
    CHECK(seen == 30 && !syscall(427, r->fd, 5, NULL, 0) && read(e, &n, 8) == 8);
    return close(e) | close(p[0]) | close(p[1]);
}

// A process ends with requests that wait, and with a ring that nobody closes.
static int leaves(void)
{
    int p[2], status;
    CHECK(!pipe(p));
    pid_t pid = fork();
    if (!pid) {
        struct ring r;
        if (ring_open(&r, 8, 0, 0))
            _exit(1);
        for (int i = 0; i < 6; i++)
            push(&r, watch(p[0], 5)); // all with one name
        _exit(enter(&r, 6, 0) != 6);
    }
    CHECK(waitpid(pid, &status, 0) == pid && !status && write(p[1], "x", 1) == 1);
    return close(p[0]) | close(p[1]);
}

static void nothing(int sig) { (void)sig; }

static void *wait_one(void *ring)
{
    struct ring *r = ring;
    long n = syscall(426, r->fd, 0, 1, 1, NULL, 8);
    return (void *)(n < 0 ? -(long)errno : n);
}

// A thread waits on a ring while another closes it and reuses the number. The
// wait goes on, and ends with the completion or with a signal.
static int closed(void)
{
    struct sigaction sa = {.sa_handler = nothing};
    CHECK(!sigaction(SIGUSR1, &sa, NULL));
    for (int i = 0; i < 2; i++) {
        struct ring r;
        pthread_t th;
        void *got;
        int p[2];
        CHECK(!pipe(p) && !ring_open(&r, 8, 0, 0));
        push(&r, watch(p[0], 1));
        CHECK(enter(&r, 1, 0) == 1 && !pthread_create(&th, NULL, wait_one, &r));
        usleep(20000); // it sleeps now
        CHECK(dup2(p[0], r.fd) == r.fd);
        usleep(20000);
        if (i)
            CHECK(!pthread_kill(th, SIGUSR1) && !pthread_join(th, &got) && (long)got == -EINTR);
        else
            CHECK(write(p[1], "x", 1) == 1 && !pthread_join(th, &got) && !got && ready(&r) == 1 && pop(&r).res == POLLIN);
        ring_close(&r);
        CHECK(!close(p[0]) && !close(p[1]));
    }
    return 0;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    long before = 0;
    for (int i = 0; i < 2; i++) {
        struct ring r;
        CHECK(!ring_open(&r, 16, 8, 1024));
        CHECK(!many(&r) && !updates(&r) && !files(&r) && !woken(&r) && !leaves() && !closed());
        ring_close(&r);
        if (!i)
            before = syscall(10000);
    }
    CHECK(syscall(10000) == before);
    puts("uring_parked ok");
    return 0;
}
