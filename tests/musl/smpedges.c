// Lost edges: blocked consumers of an edge set and a one-shot set, writers
// under a share, and a set that comes and goes on the same counters.
#include "smp.h"
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <poll.h>

enum { OBJ = 6, PIPES = 2, ROUNDS = 1500 };
static int edgeset, oneset, churn, outer, stop;
static int c[OBJ], d[OBJ], p[PIPES][2];
static atomic_long got_c[OBJ], got_d[OBJ], got_p[PIPES], sent_c[OBJ], sent_d[OBJ], sent_p[PIPES];
static atomic_int done;

static void add(int set, int op, int fd, unsigned ev, uint64_t tag)
{
    struct epoll_event e = {.events = ev, .data.u64 = tag};
    assert(!epoll_ctl(set, op, fd, &e));
}

static void *edges(void *arg)
{
    long max = 1 + (long)arg % 3;
    for (;;) {
        struct epoll_event e[3];
        int n = epoll_wait(edgeset, e, max, -1);
        assert(n > 0);
        for (int i = 0; i < n; i++) {
            uint64_t k = e[i].data.u64, v;
            if (k == 99)
                return NULL;
            if (k < OBJ) {
                if (read(c[k], &v, 8) == 8)
                    got_c[k] += v;
                else
                    assert(errno == EAGAIN);
            } else {
                char b[64];
                long r;
                while ((r = read(p[k - OBJ][0], b, sizeof b)) > 0)
                    got_p[k - OBJ] += r;
                assert(r == -1 && errno == EAGAIN);
            }
        }
    }
}

static void *ones(void *arg)
{
    (void)arg;
    for (;;) {
        struct epoll_event e;
        assert(epoll_wait(oneset, &e, 1, -1) == 1);
        uint64_t k = e.data.u64, v;
        if (k == 99)
            return NULL;
        assert(e.events == EPOLLIN && read(d[k], &v, 8) == 8); // nobody else may have it
        got_d[k] += v;
        add(oneset, EPOLL_CTL_MOD, d[k], EPOLLIN | EPOLLONESHOT | (v & 1 ? EPOLLET : 0), k);
    }
}

static void *writer(void *arg)
{
    unsigned r = (long)arg * 7919 + 1;
    for (int i = 0; i < ROUNDS; i++) {
        r = r * 1103515245 + 12345;
        int k = (r >> 16) % OBJ, q = (r >> 20) % PIPES;
        uint64_t v = 1 + (r >> 24) % 3;
        sent_c[k] += v;
        assert(write(c[k], &v, 8) == 8);
        sent_d[k] += v;
        assert(write(d[k], &v, 8) == 8);
        if (!(i % 4) && write(p[q][1], "abc", 3) == 3)
            sent_p[q] += 3;
    }
    return NULL;
}

static void *churner(void *arg)
{
    for (unsigned i = 0; !done; i++) {
        int k = i % OBJ, x = i & 1 ? c[k] : d[k], y = dup(x);
        struct epoll_event e[4];
        add(churn, EPOLL_CTL_ADD, y, EPOLLIN | (i & 2 ? EPOLLET : 0), k);
        add(churn, EPOLL_CTL_ADD, x, EPOLLIN | EPOLLOUT, k);
        for (int j = 0; j < 20; j++) {
            assert(epoll_wait(churn, e, 4, 0) >= 1); // x is always writable
            add(churn, EPOLL_CTL_MOD, x, j & 1 ? EPOLLIN | EPOLLOUT : EPOLLOUT | EPOLLET, k);
        }
        struct pollfd o = {outer, POLLIN, 0};
        assert(poll(&o, 1, 0) == 1);
        add(churn, EPOLL_CTL_DEL, y, 0, 0);
        add(churn, EPOLL_CTL_DEL, x, 0, 0);
        close(y);
    }
    return arg;
}

static long left(void)
{
    long n = 0;
    for (int i = 0; i < OBJ; i++)
        n += sent_c[i] - got_c[i] + sent_d[i] - got_d[i];
    for (int i = 0; i < PIPES; i++)
        n += sent_p[i] - got_p[i];
    return n;
}

int main(void)
{
    setbuf(stdout, NULL);
    int n = cpus();
    printf("cpus=%d\n", n);
    edgeset = epoll_create1(0), oneset = epoll_create1(0), churn = epoll_create1(0), outer = epoll_create1(0);
    stop = eventfd(0, 0);
    add(edgeset, EPOLL_CTL_ADD, stop, EPOLLIN, 99);
    add(oneset, EPOLL_CTL_ADD, stop, EPOLLIN, 99);
    add(outer, EPOLL_CTL_ADD, churn, EPOLLIN, 0);
    for (int i = 0; i < OBJ; i++) {
        c[i] = eventfd(0, EFD_NONBLOCK), d[i] = eventfd(0, EFD_NONBLOCK);
        add(edgeset, EPOLL_CTL_ADD, c[i], EPOLLIN | EPOLLET, i);
        add(oneset, EPOLL_CTL_ADD, d[i], EPOLLIN | EPOLLONESHOT, i);
    }
    for (int i = 0; i < PIPES; i++) {
        assert(!pipe2(p[i], O_NONBLOCK));
        add(edgeset, EPOLL_CTL_ADD, p[i][0], EPOLLIN | EPOLLET, OBJ + i);
    }
    pthread_t e[16], o[16], w[16], x = start(churner, 0);
    int readers = n / 2 + 1, writers = n / 2 + 2;
    for (int i = 0; i < readers; i++)
        e[i] = start(edges, i), o[i] = start(ones, i);
    for (int i = 0; i < writers; i++)
        w[i] = start(writer, i);
    for (int i = 0; i < writers; i++)
        join(w[i]);
    done = 1;
    join(x);
    double from = now();
    while (left() && now() - from < 5)
        usleep(1000);
    if (left()) {
        for (int i = 0; i < OBJ; i++)
            printf("%d: %ld/%ld %ld/%ld\n", i, got_c[i], sent_c[i], got_d[i], sent_d[i]);
        printf("lost %ld\n", left());
        return 1;
    }
    assert(!eventfd_write(stop, 1));
    for (int i = 0; i < readers; i++)
        join(e[i]), join(o[i]);
    puts("smpedges ok");
}
