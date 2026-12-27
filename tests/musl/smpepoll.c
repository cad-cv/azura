// Private epoll loops and two sets shared across fork or between threads.
// Each set must deliver every tagged write once, to any one of its callers.
#include "smp.h"
#include <sys/epoll.h>
#include <sys/eventfd.h>

enum { ROUNDS = 300 };
struct lane {
    int fd;
    atomic_int seen[2];
};
static struct lane *lanes;
static int workers, gate, ep[2], sum, tickets;

static void watch(int set, int op, int fd, uint64_t tag)
{
    struct epoll_event e = {.events = EPOLLIN | EPOLLONESHOT | EPOLLET, .data.u64 = tag};
    assert(!epoll_ctl(set, op, fd, &e));
}

static void empty(int fd)
{
    eventfd_t n;
    assert(eventfd_read(fd, &n) == -1 && errno == EAGAIN);
}

static void private_set(int id)
{
    int set = epoll_create1(0), fd = eventfd(0, EFD_NONBLOCK);
    watch(set, EPOLL_CTL_ADD, fd, 0);
    for (int i = 1; i <= 2 * ROUNDS; i++) {
        struct epoll_event e;
        eventfd_t tag = ((uint64_t)id << 32) | i, n;
        watch(set, EPOLL_CTL_MOD, fd, tag);
        assert(!epoll_wait(set, &e, 1, 0));
        assert(!eventfd_write(fd, tag));
        assert(epoll_wait(set, &e, 1, -1) == 1 && e.data.u64 == tag && e.events == EPOLLIN);
        assert(!epoll_wait(set, &e, 1, 0));
        assert(!eventfd_read(fd, &n) && n == tag);
    }
    close(fd);
    close(set);
}

// Any worker may take this batch. A repeated or skipped tag fails even
// if the number of events delivered in the end would have been right.
static int deliver(int which)
{
    struct epoll_event batch[7];
    int n = epoll_wait(ep[which], batch, 7, 0);
    assert(n >= 0 && n <= 7);
    for (int i = 0; i < n; i++) {
        uint64_t tag = batch[i].data.u64;
        unsigned id = (unsigned)tag;
        int seq = tag >> 32;
        assert(batch[i].events == EPOLLIN && id < (unsigned)workers && seq > 0 && seq <= ROUNDS);
        int expected = seq - 1;
        assert(atomic_compare_exchange_strong(&lanes[id].seen[which], &expected, seq));
    }
    return n;
}

static void *worker(void *arg)
{
    int id = (long)arg;
    eventfd_t n;
    assert(!eventfd_read(gate, &n) && n == 1);
    private_set(id);
    struct lane *own = &lanes[id];
    for (int i = 1; i <= ROUNDS; i++) {
        uint64_t tag = ((uint64_t)i << 32) | id;
        // Alternate a write to two armed sets with one to a disabled watch.
        watch(ep[0], EPOLL_CTL_MOD, own->fd, tag);
        if (i & 1)
            watch(ep[1], EPOLL_CTL_MOD, own->fd, tag);
        assert(!eventfd_write(own->fd, tag));
        if (!(i & 1))
            watch(ep[1], EPOLL_CTL_MOD, own->fd, tag);
        while (own->seen[0] < i || own->seen[1] < i) {
            int got = deliver(0);
            if (!deliver(1) && !got)
                sched_yield();
        }
        assert(!eventfd_read(own->fd, &n) && n == tag);
        assert(!eventfd_write(sum, 1));
        assert(!eventfd_read(tickets, &n) && n == 1);
    }
    return NULL;
}

static void together(int threads)
{
    size_t bytes = workers * sizeof *lanes;
    lanes = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(lanes != MAP_FAILED);
    gate = eventfd(0, EFD_SEMAPHORE);
    sum = eventfd(0, EFD_NONBLOCK);
    tickets = eventfd(workers * ROUNDS, EFD_SEMAPHORE | EFD_NONBLOCK);
    for (int j = 0; j < 2; j++)
        ep[j] = epoll_create1(0);
    for (int i = 0; i < workers; i++) {
        lanes[i].fd = eventfd(0, EFD_NONBLOCK);
        for (int j = 0; j < 2; j++) {
            atomic_init(&lanes[i].seen[j], 0);
            watch(ep[j], EPOLL_CTL_ADD, lanes[i].fd, 0);
        }
    }
    pthread_t *t = calloc(workers, sizeof *t);
    assert(t);
    for (long i = 0; i < workers; i++) {
        if (threads)
            t[i] = start(worker, i);
        else {
            pid_t pid = fork();
            assert(pid >= 0);
            if (!pid) {
                worker((void *)i);
                _exit(0);
            }
        }
    }
    assert(!eventfd_write(gate, workers));
    for (int i = 0, status; i < workers; i++) {
        if (threads)
            join(t[i]);
        else
            assert(wait(&status) > 0 && !status);
    }
    free(t);
    assert(!deliver(0) && !deliver(1));
    eventfd_t n;
    assert(!eventfd_read(sum, &n) && n == (uint64_t)workers * ROUNDS);
    empty(sum);
    empty(tickets);
    for (int i = 0; i < workers; i++) {
        assert(lanes[i].seen[0] == ROUNDS && lanes[i].seen[1] == ROUNDS);
        empty(lanes[i].fd);
        close(lanes[i].fd);
    }
    close(ep[0]);
    close(ep[1]);
    close(gate);
    close(sum);
    close(tickets);
    assert(!munmap(lanes, bytes));
}

// A thread can replace both descriptor slots between calls. Each successful
// MOD must still find the description registered under that number.
static int slot, set, counters[2];
static const uint64_t marks[] = {0x12345678abcdef09ULL, 0xfedcba9876543210ULL};

static void *replace(void *arg)
{
    for (int i = 0; i < 4 * ROUNDS; i++) {
        assert(dup2(counters[i & 1], slot) == slot);
        assert(dup2(ep[i & 1], set) == set);
    }
    return arg;
}

static void replacement(void)
{
    slot = eventfd(0, 0);
    for (int i = 0; i < 2; i++) {
        counters[i] = eventfd(1, EFD_NONBLOCK);
        ep[i] = epoll_create1(0);
        assert(dup2(counters[i], slot) == slot);
        struct epoll_event e = {.events = EPOLLIN, .data.u64 = marks[i]};
        assert(!epoll_ctl(ep[i], EPOLL_CTL_ADD, slot, &e));
    }
    set = dup(ep[1]);
    assert(set >= 0);
    pthread_t t = start(replace, 0);
    for (int i = 0; i < 8 * ROUNDS; i++) {
        struct epoll_event e = {.events = EPOLLIN, .data.u64 = marks[i & 1]};
        int rc = epoll_ctl(ep[i & 1], EPOLL_CTL_MOD, slot, &e);
        assert(!rc || (rc == -1 && errno == ENOENT));
        assert(!eventfd_write(slot, 1));
        assert(epoll_wait(set, &e, 1, 0) == 1 && e.events == EPOLLIN);
        assert(e.data.u64 == marks[0] || e.data.u64 == marks[1]);
    }
    join(t);
    eventfd_t total = 0, n;
    for (int i = 0; i < 2; i++) {
        assert(!eventfd_read(counters[i], &n) && n >= 1);
        total += n;
        close(counters[i]);
        close(ep[i]);
    }
    assert(total == 2 + 8 * ROUNDS);
    close(slot);
    close(set);
}

int main(void)
{
    setbuf(stdout, NULL);
    printf("cpus=%d\n", cpus());
    workers = cpus() + 2;
    together(0);
    together(1);
    replacement();
    puts("smpepoll ok");
}
