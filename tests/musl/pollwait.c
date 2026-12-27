// Sleeping on many objects at once: poll, select and epoll over hundreds of
// descriptors, reused descriptor numbers, datagram senders without a
// connection, a signalfd two threads ask about and pidfds of reused slots.
#include "unix.h"
#include <poll.h>
#include <pthread.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/select.h>
#include <sys/signalfd.h>
#include <sys/syscall.h>

#define MANY 300
static int fds[MANY];

static void later(int fd)
{
    int pid = fork();
    assert(pid >= 0);
    if (!pid) {
        usleep(20000);
        _exit(eventfd_write(fd, 1) != 0);
    }
}

static void joined(void)
{
    int status;
    assert(wait(&status) > 0 && !status);
}

static void many(void)
{
    static struct pollfd p[MANY];
    eventfd_t value;
    fd_set set;
    int max = 0;
    for (int i = 0; i < MANY; i++) {
        fds[i] = eventfd(0, EFD_NONBLOCK);
        assert(fds[i] >= 0);
        p[i] = (struct pollfd){fds[i], POLLIN, 0};
        max = fds[i] > max ? fds[i] : max;
    }
    for (int i = 0; i < MANY; i += 149) {
        later(fds[i]);
        assert(poll(p, MANY, 5000) == 1 && p[i].revents == POLLIN);
        assert(!eventfd_read(fds[i], &value));
        joined();
        later(fds[i]);
        FD_ZERO(&set);
        for (int k = 0; k < MANY; k++)
            FD_SET(fds[k], &set);
        assert(select(max + 1, &set, 0, 0, &(struct timeval){5, 0}) == 1 && FD_ISSET(fds[i], &set));
        assert(!eventfd_read(fds[i], &value));
        joined();
    }
    assert(poll(p, MANY, 10) == 0);
    // The same descriptor twice links twice.
    struct pollfd twice[8];
    for (int i = 0; i < 8; i++)
        twice[i] = (struct pollfd){fds[i / 4], POLLIN, 0};
    later(fds[1]);
    assert(poll(twice, 8, 5000) == 4);
    assert(!eventfd_read(fds[1], &value));
    joined();
}

// All of fds are open. Level watches rotate, idle ones cost nothing.
static void sets(void)
{
    int ep = epoll_create1(0), outer = epoll_create1(0);
    struct epoll_event e[MANY], one = {.events = EPOLLIN, .data.fd = ep};
    eventfd_t value;
    for (int i = 0; i < MANY; i++) {
        struct epoll_event w = {.events = EPOLLIN, .data.fd = i};
        assert(!epoll_ctl(ep, EPOLL_CTL_ADD, fds[i], &w));
    }
    assert(!epoll_ctl(outer, EPOLL_CTL_ADD, ep, &one));
    assert(epoll_wait(ep, e, MANY, 0) == 0 && epoll_wait(outer, e, 1, 0) == 0);
    later(fds[250]);
    assert(epoll_wait(outer, e, 1, 5000) == 1 && e->data.fd == ep);
    assert(epoll_wait(ep, e, MANY, 0) == 1 && e->data.fd == 250);
    assert(epoll_wait(ep, e, MANY, 0) == 1 && e->data.fd == 250);
    joined();
    for (int i = 0; i < 3; i++)
        assert(!eventfd_write(fds[i], 1));
    unsigned seen = 0;
    for (int i = 0; i < 4; i++) {
        assert(epoll_wait(ep, e, 1, 0) == 1);
        seen |= e->data.fd == 250 ? 8 : 1u << e->data.fd;
    }
    assert(seen == 15);
    assert(!epoll_ctl(ep, EPOLL_CTL_DEL, fds[1], 0) && epoll_wait(ep, e, MANY, 0) == 3);
    FAIL(epoll_ctl(ep, EPOLL_CTL_DEL, fds[1], 0), ENOENT);
    assert(!eventfd_read(fds[0], &value) && !eventfd_read(fds[2], &value) && !eventfd_read(fds[250], &value));
    assert(epoll_wait(ep, e, MANY, 0) == 0 && epoll_wait(outer, e, 1, 0) == 0);

    // A number reused while the old description lives on names a second watch.
    int copy = dup(fds[5]), number = fds[5];
    assert(copy >= 0 && !close(number));
    fds[5] = eventfd(0, EFD_NONBLOCK);
    assert(fds[5] == number);
    one.data.fd = 1000;
    assert(!epoll_ctl(ep, EPOLL_CTL_ADD, number, &one));
    FAIL(epoll_ctl(ep, EPOLL_CTL_ADD, number, &one), EEXIST);
    assert(!eventfd_write(copy, 1) && epoll_wait(ep, e, MANY, 0) == 1 && e->data.fd == 5);
    assert(!eventfd_write(number, 1) && epoll_wait(ep, e, MANY, 0) == 2);
    assert(!close(copy) && epoll_wait(ep, e, MANY, 0) == 1 && e->data.fd == 1000);
    assert(!close(ep) && !close(outer));
    for (int i = 0; i < MANY; i++)
        assert(!close(fds[i]));
}

static void *drain(void *arg)
{
    char c;
    usleep(20000);
    while (recv(*(int *)arg, &c, 1, MSG_DONTWAIT) == 1) {}
    return 0;
}

// sendto without a connection waits for room at a target it only names.
static void datagrams(void)
{
    int a = socket(AF_UNIX, SOCK_DGRAM, 0), b = socket(AF_UNIX, SOCK_DGRAM, 0);
    struct sockaddr_un to = {.sun_family = AF_UNIX};
    socklen_t len = sizeof to;
    assert(a >= 0 && b >= 0 && !bind(b, (void *)&to, 2) && !getsockname(b, (void *)&to, &len));
    int queued = 0;
    while (sendto(a, "x", 1, MSG_DONTWAIT, (void *)&to, len) == 1)
        queued++;
    assert(errno == EAGAIN && queued);
    pthread_t thread;
    assert(!pthread_create(&thread, 0, drain, &b));
    assert(sendto(a, "y", 1, 0, (void *)&to, len) == 1);
    assert(!pthread_join(thread, 0) && !close(a) && !close(b));
}

static int set;
static void *ask(void *arg)
{
    struct epoll_event e;
    *(int *)arg = epoll_wait(set, &e, 1, 0);
    return 0;
}

// Pending for one thread only. An answer to the other must not hide it, though
// Linux does lose the event here.
static void personal(void)
{
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    assert(!pthread_sigmask(SIG_BLOCK, &mask, 0));
    int fd = signalfd(-1, &mask, 0), other = -1;
    struct epoll_event e = {.events = EPOLLIN};
    set = epoll_create1(0);
    assert(fd >= 0 && set >= 0 && !epoll_ctl(set, EPOLL_CTL_ADD, fd, &e));
    assert(!syscall(SYS_tgkill, getpid(), syscall(SYS_gettid), SIGUSR1));
    pthread_t thread;
    assert(!pthread_create(&thread, 0, ask, &other) && !pthread_join(thread, 0) && other == 0);
    assert(epoll_wait(set, &e, 1, 0) == 1);
    struct signalfd_siginfo info;
    assert(read(fd, &info, sizeof info) == sizeof info && epoll_wait(set, &e, 1, 0) == 0);
    assert(!close(fd) && !close(set));
}

// Processes that come later in the same slot are none of an old pidfd's business.
static void processes(void)
{
    int pid = fork(), ep = epoll_create1(0);
    if (!pid)
        pause();
    int fd = syscall(SYS_pidfd_open, pid, 0);
    struct epoll_event e = {.events = EPOLLIN | EPOLLET};
    assert(fd >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e) && !epoll_wait(ep, &e, 1, 0));
    assert(!kill(pid, SIGKILL) && epoll_wait(ep, &e, 1, 5000) == 1 && (e.events & EPOLLIN));
    assert(waitpid(pid, 0, 0) == pid);
    epoll_wait(ep, &e, 1, 0); // reaping hangs up, an edge of its own
    for (int i = 0; i < 8; i++) {
        if (!(pid = fork()))
            _exit(0);
        assert(waitpid(pid, 0, 0) == pid && !epoll_wait(ep, &e, 1, 0));
    }
    assert(!close(fd) && !close(ep));
}

int main(void)
{
    many();
    sets();
    datagrams();
    personal();
    processes();
    puts("pollwait ok");
    return 0;
}
