// Nested epoll sets: readiness, edges, loop and depth limits, teardown.
// Every expectation also holds on Linux, where this program runs.
#include "unix.h"
#include <poll.h>
#include <stdbool.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>

static void add(int ep, int fd, uint32_t events)
{
    struct epoll_event e = {.events = events, .data.fd = fd};
    assert(!epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e));
}

static int ready(int ep)
{
    struct epoll_event e;
    int n = epoll_wait(ep, &e, 1, 0);
    assert(n >= 0 && (!n || e.events == EPOLLIN));
    return n;
}

static bool readable(int ep)
{
    struct pollfd p = {ep, POLLIN | POLLOUT, 0};
    int n = poll(&p, 1, 0);
    assert(n >= 0 && (!n || p.revents == POLLIN));
    return n;
}

// MOD can make a sleeping set ready without a write to the counter.
static void rearm(bool nested, bool poll_set)
{
    int inner = epoll_create1(0), set = nested ? epoll_create1(0) : inner;
    int fd = eventfd(2, EFD_SEMAPHORE);
    struct epoll_event e;
    add(inner, fd, EPOLLIN | EPOLLONESHOT);
    assert(ready(inner) && !ready(inner));
    if (nested)
        add(set, inner, EPOLLIN);
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        usleep(30000);
        struct epoll_event mod = {.events = EPOLLIN | EPOLLONESHOT, .data.fd = fd};
        _exit(epoll_ctl(inner, EPOLL_CTL_MOD, fd, &mod));
    }
    if (poll_set) {
        struct pollfd p = {set, POLLIN, 0};
        assert(poll(&p, 1, 5000) == 1 && p.revents == POLLIN);
    }
    assert(epoll_wait(set, &e, 1, poll_set ? 0 : 5000) == 1 && e.data.fd == (nested ? inner : fd));
    reap(pid);
    if (nested) {
        assert(ready(inner) && !ready(set));
        close(set);
    }
    eventfd_t n;
    assert(!eventfd_read(fd, &n) && n == 1 && !ready(inner));
    close(fd);
    close(inner);
}

// Two open descriptions can be watched under the same descriptor number.
static void reuse(void)
{
    int set = epoll_create1(0), fd = eventfd(1, 0), saved = dup(fd);
    int other = eventfd(0, 0);
    struct epoll_event e = {.events = EPOLLOUT | EPOLLET, .data.fd = other};
    add(set, fd, EPOLLIN);
    assert(saved >= 0 && dup2(other, fd) == fd);
    FAIL(epoll_ctl(set, EPOLL_CTL_MOD, fd, &e), ENOENT);
    add(set, fd, EPOLLIN);
    assert(!epoll_ctl(set, EPOLL_CTL_MOD, fd, &e));
    assert(epoll_wait(set, &e, 1, 0) == 1 && e.data.fd == fd && e.events == EPOLLIN);
    assert(epoll_wait(set, &e, 1, 0) == 1 && e.data.fd == other && e.events == EPOLLOUT);
    close(saved);
    assert(!ready(set));
    close(fd);
    close(other);
    close(set);
}

// Pipe edges and counter levels share one rotation. Closing the last
// writer while the one-shot watch is disabled must show up on rearm.
static void mixed(void)
{
    int p[2], fd = eventfd(0, EFD_NONBLOCK), ep = epoll_create1(0);
    assert(!pipe2(p, O_NONBLOCK));
    add(ep, p[0], EPOLLIN | EPOLLONESHOT);
    add(ep, fd, EPOLLIN);
    struct epoll_event e[2];
    assert(!epoll_wait(ep, e, 2, 0));
    assert(!eventfd_write(fd, 3) && write(p[1], "a", 1) == 1);
    assert(epoll_wait(ep, e, 1, 0) == 1 && e[0].data.fd == fd);
    assert(epoll_wait(ep, e, 2, 0) == 2 && e[0].data.fd == p[0] && e[1].data.fd == fd);
    assert(!close(p[1]) && epoll_wait(ep, e, 2, 0) == 1 && e[0].data.fd == fd);
    eventfd_t n;
    assert(!eventfd_read(fd, &n) && n == 3);
    e[0] = (struct epoll_event){.events = EPOLLIN | EPOLLET, .data.fd = p[0]};
    assert(!epoll_ctl(ep, EPOLL_CTL_MOD, p[0], e));
    assert(epoll_wait(ep, e, 2, 0) == 1 && e[0].data.fd == p[0]);
    assert(e[0].events == (EPOLLIN | EPOLLHUP) && !ready(ep));
    close(p[0]);
    close(fd);
    close(ep);
}

// Two aliases per set, with the same counter in many sets. Drop the
// watches in stages until the counter is on its own again.
static void fanout(void)
{
    int fd = eventfd(0, EFD_NONBLOCK), alias = dup(fd), sets[10];
    for (int i = 0; i < 10; i++) {
        sets[i] = epoll_create1(0);
        add(sets[i], fd, EPOLLIN | EPOLLET);
    }
    for (int i = 9; i >= 0; i--)
        add(sets[i], alias, EPOLLIN | EPOLLONESHOT);
    for (int n = 10; n >= 0; n--) {
        assert(!eventfd_write(fd, n + 1));
        for (int i = 0; i < n; i++) {
            struct epoll_event e[2];
            assert(epoll_wait(sets[i], e, 2, 0) == (n == 10 ? 2 : 1));
            if (n == 10)
                assert((e[0].data.fd == fd && e[1].data.fd == alias) ||
                       (e[0].data.fd == alias && e[1].data.fd == fd));
            else
                assert(e[0].data.fd == fd);
            assert(!ready(sets[i]));
        }
        eventfd_t value;
        assert(!eventfd_read(alias, &value) && value == (eventfd_t)n + 1);
        if (n)
            assert(!close(sets[n - 1]));
    }
    close(alias);
    close(fd);
}

// One counter feeds a sleeping poll via two sets and directly. A disabled
// one-shot in a third set stays silent until a MOD makes it ready again.
static void linked(void)
{
    int fd = eventfd(1, EFD_NONBLOCK), off = epoll_create1(0);
    int a = epoll_create1(0), b = epoll_create1(0);
    add(off, fd, EPOLLIN | EPOLLONESHOT);
    eventfd_t value;
    assert(ready(off) && !eventfd_read(fd, &value) && value == 1);
    add(a, fd, EPOLLIN);
    add(b, fd, EPOLLIN | EPOLLET);
    struct pollfd p[] = {{a, POLLIN, 0}, {b, POLLIN, 0}, {fd, POLLIN, 0}, {off, POLLIN, 0}};
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        usleep(30000);
        _exit(eventfd_write(fd, 42));
    }
    assert(poll(p, 4, 5000) == 3);
    assert(p[0].revents == POLLIN && p[1].revents == POLLIN && p[2].revents == POLLIN && !p[3].revents);
    reap(pid);
    assert(ready(a) && ready(b) && ready(a) && !ready(b) && !ready(off));
    struct epoll_event e = {.events = EPOLLIN | EPOLLONESHOT};
    assert(!epoll_ctl(off, EPOLL_CTL_MOD, fd, &e) && ready(off) && !ready(off));
    assert(!eventfd_read(fd, &value) && value == 42 && !readable(a));
    close(a);
    close(b);
    close(off);
    close(fd);
}

int main(void)
{
    alarm(25);
    rearm(false, false);
    rearm(false, true);
    rearm(true, false);
    reuse();
    mixed();
    fanout();
    linked();
    int fd = eventfd(0, EFD_NONBLOCK);
    int inner = epoll_create1(0), outer = epoll_create1(0), edge = epoll_create1(0);
    struct epoll_event e = {.events = EPOLLIN};
    eventfd_t n;
    FAIL(epoll_ctl(outer, EPOLL_CTL_ADD, outer, &e), EINVAL);
    add(inner, fd, EPOLLIN);
    add(outer, inner, EPOLLIN);
    add(edge, inner, EPOLLIN | EPOLLET);
    FAIL(epoll_ctl(inner, EPOLL_CTL_ADD, outer, &e), ELOOP);
    assert(!ready(outer) && !ready(edge) && !readable(inner) && !readable(outer));
    assert(!eventfd_write(fd, 1));
    assert(readable(inner) && readable(outer) && ready(outer) && ready(outer));
    assert(ready(edge) && !ready(edge));
    // The next event of the inner set is a new edge for the outer one.
    assert(!eventfd_write(fd, 1) && ready(edge) && !ready(edge));
    assert(!eventfd_read(fd, &n) && !ready(edge) && !ready(outer) && !readable(outer));

    // An inner edge watch, once consumed, no longer reads as ready.
    e.events = EPOLLIN | EPOLLET;
    assert(!epoll_ctl(inner, EPOLL_CTL_MOD, fd, &e));
    assert(!eventfd_write(fd, 1) && readable(inner) && ready(outer));
    assert(ready(inner) && !readable(inner) && !ready(outer));

    // Sleep on the outer set until the innermost descriptor changes.
    pid_t pid = fork();
    if (!pid) {
        usleep(30000);
        _exit(eventfd_write(fd, 1));
    }
    assert(epoll_wait(outer, &e, 1, 5000) == 1 && e.data.fd == inner);
    reap(pid);
    // Closing the inner set removes it from both outer ones.
    close(inner);
    assert(!ready(outer) && !ready(edge));
    close(outer);
    close(edge);

    // Chains end at five levels, whichever end is extended.
    int chain[8], levels = 0;
    for (int i = 0; i < 8; i++)
        chain[i] = epoll_create1(0);
    e = (struct epoll_event){.events = EPOLLIN};
    add(chain[0], fd, EPOLLIN);
    while (levels < 7 && !epoll_ctl(chain[levels + 1], EPOLL_CTL_ADD, chain[levels], &e))
        levels++;
    printf("levels %d\n", levels);
    assert(errno == ELOOP && levels == 5 - 1);
    assert(readable(chain[levels]));
    for (int i = 0; i < 8; i++)
        close(chain[i]);
    for (int i = 0; i < 8; i++)
        chain[i] = epoll_create1(0);
    for (levels = 0; levels < 7; levels++)
        if (epoll_ctl(chain[7 - levels - 1], EPOLL_CTL_ADD, chain[7 - levels], &e))
            break;
    printf("levels %d\n", levels);
    assert(errno == ELOOP);
    for (int i = 0; i < 8; i++)
        close(chain[i]);
    close(fd);
    puts("epollnest ok");
}
