// Nonblocking connect, descriptor readiness and synchronized cancellation.
// Replacing a sleeping receive buffer must never write the new page.
#include "inet.h"
#include <sys/mman.h>
#include <sys/syscall.h>
#include <stdatomic.h>
#include <sys/select.h>

static volatile sig_atomic_t hits;
static atomic_int tid;
static int fd, listener, connecting;
static char *page;
static void handler(int n) { hits += n == SIGUSR1 || n == SIGPIPE; }
static void *block(void *unused)
{
    (void)unused;
    tid = syscall(SYS_gettid);
    int r = connecting ? connect(fd, (void *)page, 16)
            : listener ? accept(fd, NULL, NULL)
                       : recv(fd, page, 1, 0);
    return (void *)(long)(r < 0 ? -errno : r);
}
static void cancel(int kind)
{
    struct sockaddr_in a = loop(18200 + kind);
    int l = server(a, 1), c = -1;
    listener = kind == 0;
    connecting = kind == 4;
    if (connecting) {
        fd = sock(SOCK_STREAM);
        struct sockaddr_in target = host(18009);
        target.sin_addr.s_addr = inet_addr("10.0.2.250");
        memcpy(page, &target, 16);
    } else if (listener)
        fd = l;
    else {
        c = dial(a);
        fd = accept(l, NULL, NULL);
        assert(fd >= 0);
    }
    pthread_t thread;
    tid = 0;
    assert(!pthread_create(&thread, NULL, block, NULL));
    while (!tid || syscall(10001, tid) != 1)
        sched_yield();
    if (kind < 2)
        assert(!close(fd));
    if (kind == 2)
        assert(!pthread_kill(thread, SIGUSR1));
    if (kind >= 3) {
        assert(!munmap(page, 4096));
        assert(mmap(page, 4096, 3, MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, -1, 0) == page);
        if (!connecting)
            assert(write(c, "a", 1) == 1);
    }
    void *r;
    assert(!pthread_join(thread, &r));
    assert((long)r == (kind < 2 ? -EBADF : kind == 2 ? -EINTR : -EFAULT));
    assert(!*page);
    if (kind >= 2)
        close(fd);
    if (!listener) {
        close(c);
        close(l);
    }
}
static void readiness(void)
{
    struct sockaddr_in a = loop(18180);
    int l = server(a, 1), c = sock(SOCK_STREAM | SOCK_NONBLOCK);
    int d = sock(SOCK_STREAM);
    FAIL(bind(d, SA(a), 16), EADDRINUSE);
    close(d);
    FAIL(connect(c, SA(a), 16), EINPROGRESS);
    struct pollfd p = {c, POLLOUT, 0};
    assert(poll(&p, 1, 1000) == 1 && p.revents == POLLOUT && !option(c, SOL_SOCKET, SO_ERROR));
    int peer = accept4(l, NULL, NULL, SOCK_CLOEXEC);
    assert(peer >= 0 && (fcntl(peer, F_GETFD) & FD_CLOEXEC));
    int ep = epoll_create1(0);
    struct epoll_event e = {.events = EPOLLIN | EPOLLRDHUP};
    assert(!epoll_ctl(ep, EPOLL_CTL_ADD, c, &e));
    assert(epoll_wait(ep, &e, 1, 0) == 0);
    assert(write(peer, "ab", 2) == 2);
    fd_set set;
    FD_ZERO(&set);
    FD_SET(c, &set);
    assert(pselect(c + 1, &set, NULL, NULL, NULL, NULL) == 1);
    assert(epoll_wait(ep, &e, 1, 1000) == 1 && (e.events & EPOLLIN));
    char b[2];
    assert(read(c, b, 2) == 2);
    assert(!shutdown(peer, SHUT_WR));
    p.events = POLLIN | POLLRDHUP;
    assert(ppoll(&p, 1, NULL, NULL) == 1 && (p.revents & POLLRDHUP));
    assert(!read(c, b, 2));
    assert(!shutdown(c, SHUT_WR));
    FAIL(write(c, b, 1), EPIPE);
    close(c);
    close(l);
    close(peer);
    close(ep);
    c = sock(SOCK_STREAM | SOCK_NONBLOCK);
    FAIL(connect(c, SA(a), 16), EINPROGRESS);
    p = (struct pollfd){c, POLLOUT, 0};
    assert(poll(&p, 1, 1000) == 1 && (p.revents & POLLERR));
    assert(option(c, SOL_SOCKET, SO_ERROR) == ECONNREFUSED && !option(c, SOL_SOCKET, SO_ERROR));
    close(c);
}
int main(void)
{
    struct sigaction sa = {.sa_handler = handler};
    assert(!sigaction(SIGUSR1, &sa, NULL) && !sigaction(SIGPIPE, &sa, NULL));
    page = mmap(NULL, 4096, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(page != MAP_FAILED);
    readiness();
    for (int j = 0; j < 5; j++)
        cancel(j);
    assert(hits == 2);
    puts("inetwait ok");
}
