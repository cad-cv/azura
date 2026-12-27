// Lost wakeups on pipes. Writes and reads that nobody waits for skip the
// exclusive kernel lock (kernel/fast.c), so one that races with a task going
// to sleep in read, write, poll, select or epoll must still wake it, promptly.
#include "smp.h"
#include <poll.h>
#include <stdbool.h>
#include <sys/epoll.h>
#include <sys/select.h>

#define ROUNDS 3000
#define LIMIT 5000 // ms, only a lost wakeup takes that long
enum { READ, POLL, MANY, SELECT, LEVEL, EDGE, NESTED, KINDS };
static int ping[KINDS][2], pong[KINDS][2], quiet[8][2];
static atomic_int stop;

static int watch(int fd, unsigned events)
{
    int ep = epoll_create1(0);
    struct epoll_event e = {.events = events};
    assert(ep >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e));
    return ep;
}

static void await(int kind, int fd, int ep)
{
    struct epoll_event e;
    struct pollfd p[9] = {{.fd = fd, .events = POLLIN}};
    if (kind == POLL)
        assert(poll(p, 1, LIMIT) == 1);
    else if (kind == MANY) {
        for (int i = 0; i < 8; i++)
            p[i + 1] = (struct pollfd){.fd = quiet[i][0], .events = POLLIN};
        assert(poll(p, 9, LIMIT) == 1 && p[0].revents == POLLIN);
    } else if (kind == SELECT) {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(fd, &set);
        assert(select(fd + 1, &set, NULL, NULL, &(struct timeval){LIMIT / 1000, 0}) == 1);
    } else if (kind != READ)
        assert(epoll_wait(ep, &e, 1, LIMIT) == 1);
}

static void *echo(void *arg)
{
    int kind = (long)arg, fd = ping[kind][0], ep = -1, inner = -1;
    if (kind >= LEVEL)
        ep = watch(fd, kind == EDGE ? EPOLLIN | EPOLLET : EPOLLIN);
    if (kind == NESTED)
        ep = watch(inner = ep, EPOLLIN);
    for (int i = 0; i < ROUNDS; i++) {
        char c;
        await(kind, fd, ep);
        assert(read(fd, &c, 1) == 1 && c == (char)i);
        assert(write(pong[kind][1], &c, 1) == 1);
    }
    if (ep >= 0)
        assert(!close(ep));
    if (inner >= 0)
        assert(!close(inner));
    return NULL;
}

// Lets the other side get anywhere between running and fast asleep.
static void *send(void *arg)
{
    int kind = (long)arg;
    unsigned seed = kind + 1;
    for (int i = 0; i < ROUNDS; i++) {
        char c = i;
        for (volatile int n = rand_r(&seed) % 4000; n; n--)
            ;
        assert(write(ping[kind][1], &c, 1) == 1);
        struct pollfd p = {.fd = pong[kind][0], .events = POLLIN};
        assert(poll(&p, 1, LIMIT) == 1);
        assert(read(pong[kind][0], &c, 1) == 1 && c == (char)i);
    }
    return NULL;
}

// Writers wait for room while the reader drains, in read's fast path at best.
#define TOTAL (4 << 20)
static int full[2];
static void *drain(void *arg)
{
    static char buf[4096];
    for (size_t got = 0; got < TOTAL;) {
        ssize_t n = read(full[0], buf, sizeof buf);
        assert(n > 0);
        got += n;
    }
    return arg;
}

static void *fill(void *arg)
{
    static char buf[4096];
    for (size_t sent = 0; sent < TOTAL;) {
        struct pollfd p = {.fd = full[1], .events = POLLOUT};
        assert(poll(&p, 1, LIMIT) == 1 && p.revents == POLLOUT);
        ssize_t n = write(full[1], buf, sizeof buf);
        assert(n > 0 || errno == EAGAIN);
        sent += n > 0 ? n : 0;
    }
    return arg;
}

// Keeps other cores in shared calls on a pipe of its own.
static void *noise(void *arg)
{
    int p[2];
    char buf[512] = {0};
    assert(!pipe(p));
    while (!stop) {
        assert(write(p[1], buf, sizeof buf) == sizeof buf);
        assert(read(p[0], buf, sizeof buf) == sizeof buf);
    }
    assert(!close(p[0]) && !close(p[1]));
    return arg;
}

// The writer makes no other call that could schedule the reader. An idle core
// has to be told at once, not find the task at some later tick.
#define PROMPT 60
static atomic_int seen;
static void *listener(void *arg)
{
    int kind = (long)arg, fd = ping[kind][0], ep = -1, inner = -1;
    if (kind >= LEVEL)
        ep = watch(fd, kind == EDGE ? EPOLLIN | EPOLLET : EPOLLIN);
    if (kind == NESTED)
        ep = watch(inner = ep, EPOLLIN);
    for (int i = 0; i < PROMPT; i++) {
        char c;
        await(kind, fd, ep);
        assert(read(fd, &c, 1) == 1);
        seen = i + 1;
    }
    if (ep >= 0)
        assert(!close(ep));
    if (inner >= 0)
        assert(!close(inner));
    return NULL;
}

static void prompt(int kind)
{
    int late = 0;
    seen = 0;
    pthread_t t = start(listener, kind);
    for (int i = 0; i < PROMPT; i++) {
        usleep(2000); // the reader sleeps by now
        double from = now();
        assert(write(ping[kind][1], "x", 1) == 1);
        while (seen <= i)
            ;
        late += now() - from > .004;
    }
    join(t);
    printf("kind %d late %d of %d\n", kind, late, PROMPT);
    assert(cpus() < 2 || late < PROMPT / 2);
}

static void hung(int sig)
{
    (void)sig;
    static const char text[] = "a blocked read or write was never woken\n";
    write(2, text, sizeof text - 1);
    _exit(1);
}

int main(void)
{
    printf("cpus=%d\n", cpus());
    assert(signal(SIGALRM, hung) != SIG_ERR);
    for (int i = 0; i < 8; i++)
        assert(!pipe(quiet[i]));
    // On one core it would only cost every handoff a whole time slice.
    bool crowd = cpus() > 1;
    pthread_t loud = crowd ? start(noise, 0) : 0;
    for (long kind = 0; kind < KINDS; kind++) {
        alarm(40);
        assert(!pipe(ping[kind]) && !pipe(pong[kind]));
        pthread_t a = start(echo, kind), b = start(send, kind);
        join(a);
        join(b);
    }
    alarm(40);
    assert(!pipe2(full, 0) && !fcntl(full[1], F_SETFL, O_NONBLOCK));
    pthread_t a = start(fill, 0), b = start(drain, 0);
    join(a);
    join(b);
    stop = 1;
    if (crowd)
        join(loud);
    for (int kind = 0; kind < KINDS; kind++) {
        alarm(40);
        prompt(kind);
    }
    alarm(0);
    puts("smpwake ok");
    return 0;
}
