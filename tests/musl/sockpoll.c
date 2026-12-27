// Readiness transitions through poll, ppoll, pselect and epoll.
// Check atomic masks and both interrupted and restarted socket waits.
#include "unix.h"
#include <poll.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sched.h>

static volatile sig_atomic_t hits;
static void handler(int sig)
{
    hits += sig == SIGUSR1;
}

static int events(int fd)
{
    struct pollfd p = {fd, POLLIN | POLLOUT | POLLRDHUP, 0};
    assert(poll(&p, 1, 0) >= 0);
    return p.revents;
}

static void signals(int fd, int writer, int ep)
{
    struct sigaction sa = {.sa_handler = handler};
    assert(!sigaction(SIGUSR1, &sa, NULL));
    sigset_t mask, empty, got;
    sigemptyset(&empty);
    mask = empty;
    sigaddset(&mask, SIGUSR1);
    assert(!sigprocmask(SIG_BLOCK, &mask, NULL));
    for (int i = 0; i < 3; i++) {
        assert(!raise(SIGUSR1));
        struct pollfd p = {fd, POLLIN, 0};
        fd_set r;
        FD_ZERO(&r);
        FD_SET(fd, &r);
        struct epoll_event e;
        int rc = i == 0   ? ppoll(&p, 1, NULL, &empty)
                 : i == 1 ? pselect(fd + 1, &r, NULL, NULL, NULL, &empty)
                          : epoll_pwait(ep, &e, 1, -1, &empty);
        assert(rc < 0 && errno == EINTR && hits == i + 1);
        assert(!sigprocmask(SIG_BLOCK, NULL, &got) && sigismember(&got, SIGUSR1));
    }
    assert(!sigprocmask(SIG_SETMASK, &empty, NULL));
    assert(!fcntl(fd, F_SETFL, 0));
    for (int restart = 0; restart < 2; restart++) {
        sa.sa_flags = restart ? SA_RESTART : 0;
        assert(!sigaction(SIGUSR1, &sa, NULL));
        pid_t child = fork();
        assert(child >= 0);
        if (!child) {
            pid_t parent = getppid();
            while (syscall(10001, parent) != 1)
                sched_yield();
            assert(!kill(parent, SIGUSR1));
            if (restart)
                assert(write(writer, "x", 1) == 1);
            _exit(0);
        }
        char c;
        if (restart)
            assert(recv(fd, &c, 1, 0) == 1 && c == 'x');
        else
            FAIL(recv(fd, &c, 1, 0), EINTR);
        reap(child);
        assert(hits == 4 + restart);
    }
}

int main(void)
{
    struct sockaddr_un a = ABSTRACT;
    int l = endpoint(SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC);
    assert(!bind(l, SA(a), 6) && !listen(l, 1));
    assert(!events(l));
    FAIL(accept(l, NULL, NULL), EAGAIN);
    int ep = epoll_create1(0);
    struct epoll_event e = {.events = EPOLLIN | EPOLLRDHUP, .data.u64 = 456};
    assert(ep >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, l, &e));
    assert(!epoll_wait(ep, &e, 1, 0));
    int c = endpoint(SOCK_STREAM);
    assert(!connect(c, SA(a), 6) && events(l) == POLLIN);
    assert(epoll_wait(ep, &e, 1, 0) == 1 && e.events == EPOLLIN && e.data.u64 == 456);
    int p = accept4(l, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    assert(p >= 0 && fcntl(p, F_GETFD) == FD_CLOEXEC && (fcntl(p, F_GETFL) & O_NONBLOCK));
    assert(!events(l) && events(p) == POLLOUT);
    assert(!shutdown(l, SHUT_RDWR));
    assert(events(l) == (POLLIN | POLLRDHUP | POLLHUP));
    int refused = endpoint(SOCK_STREAM);
    FAIL(connect(refused, SA(a), 6), ECONNREFUSED);
    close(refused);
    close(l);
    char ch;
    FAIL(read(p, &ch, 1), EAGAIN);
    FAIL(recv(c, &ch, 1, MSG_DONTWAIT), EAGAIN);
    e.events = EPOLLIN | EPOLLRDHUP;
    assert(!epoll_ctl(ep, EPOLL_CTL_ADD, p, &e));
    signals(p, c, ep);
    int on = 1;
    assert(!ioctl(c, FIONBIO, &on) && (fcntl(c, F_GETFL) & O_NONBLOCK));
    static char buf[300000];
    assert(write(c, buf, sizeof buf) == 212992);
    FAIL(write(c, buf, 1), EAGAIN);
    assert(!(events(c) & POLLOUT));
    struct timespec zero = {0};
    struct pollfd pollfd = {p, POLLIN, 0};
    assert(ppoll(&pollfd, 1, &zero, NULL) == 1 && pollfd.revents == POLLIN);
    fd_set r;
    FD_ZERO(&r);
    FD_SET(p, &r);
    assert(pselect(p + 1, &r, NULL, NULL, &zero, NULL) == 1 && FD_ISSET(p, &r));
    assert(epoll_wait(ep, &e, 1, 0) == 1 && e.events == EPOLLIN);
    assert(read(p, buf, sizeof buf) == 212992);
    assert(events(c) == POLLOUT && !epoll_wait(ep, &e, 1, 0));
    assert(!shutdown(c, SHUT_WR));
    assert(events(p) == (POLLIN | POLLOUT | POLLRDHUP));
    assert(epoll_wait(ep, &e, 1, 0) == 1 && e.events == (EPOLLIN | EPOLLRDHUP));
    close(c);
    assert(events(p) == (POLLIN | POLLOUT | POLLRDHUP | POLLHUP));
    assert(epoll_wait(ep, &e, 1, 0) == 1 && (e.events & EPOLLHUP));
    close(p);
    assert(!epoll_wait(ep, &e, 1, 0));
    close(ep);

    int sv[2];
    pair(SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, sv);
    assert(fcntl(sv[0], F_GETFD) == FD_CLOEXEC && (fcntl(sv[1], F_GETFL) & O_NONBLOCK));
    assert(write(sv[0], "x", 1) == 1);
    close(sv[1]);
    assert(events(sv[0]) & POLLERR);
    int error;
    socklen_t size = sizeof error;
    assert(!getsockopt(sv[0], SOL_SOCKET, SO_ERROR, &error, &size) && error == ECONNRESET);
    assert(!(events(sv[0]) & POLLERR));
    close(sv[0]);
    puts("sockpoll ok");
}
