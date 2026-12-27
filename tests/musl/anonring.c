// timerfd, signalfd and pidfd together with io_uring and edge-triggered epoll.
// A signal that a ring read from a signalfd must not be delivered again.
#include "uring.h"
#include <signal.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <sys/wait.h>

static volatile int caught;
static void on_signal(int s) { (void)s; caught++; }

static int reads(struct ring *r)
{
    int timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
    struct itimerspec at = {.it_value = {0, 30000000}};
    uint64_t count = 0;
    CHECK(timer >= 0 && !timerfd_settime(timer, 0, &at, NULL));
    CHECK(one(r, (struct sqe){.op = 22, .fd = timer, .addr = (uintptr_t)&count, .len = 8, .off = -1}) == 8 && count == 1);

    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    signal(SIGUSR1, on_signal);
    CHECK(!sigprocmask(SIG_BLOCK, &set, NULL));
    int fd = signalfd(-1, &set, SFD_CLOEXEC);
    struct signalfd_siginfo info = {0};
    CHECK(fd >= 0 && !syscall(SYS_tgkill, getpid(), syscall(SYS_gettid), SIGUSR1));
    CHECK(one(r, (struct sqe){.op = 22, .fd = fd, .addr = (uintptr_t)&info, .len = sizeof info, .off = -1}) == sizeof info);
    CHECK(info.ssi_signo == SIGUSR1);
    CHECK(!sigpending(&set) && !sigismember(&set, SIGUSR1));
    sigaddset(&set, SIGUSR1);
    CHECK(!sigprocmask(SIG_UNBLOCK, &set, NULL) && !caught);
    close(timer);
    close(fd);
    return 0;
}

static int edges(struct ring *r)
{
    int ep = epoll_create1(0), p[2];
    struct epoll_event e = {EPOLLIN | EPOLLET, {.fd = 1}}, out;
    CHECK(ep >= 0 && !pipe(p) && !epoll_ctl(ep, EPOLL_CTL_ADD, r->fd, &e));
    CHECK(epoll_wait(ep, &out, 1, 0) == 0);
    push(r, (struct sqe){.op = 0, .data = 3});
    CHECK(enter(r, 1, 0) == 1 && epoll_wait(ep, &out, 1, 1000) == 1 && out.data.fd == 1);
    CHECK(epoll_wait(ep, &out, 1, 0) == 0); // still readable, but no new edge
    CHECK(pop(r).data == 3);

    // Splice reports pipe edges as write and read do.
    int q[2];
    e.data.fd = 2;
    CHECK(!pipe(q) && !epoll_ctl(ep, EPOLL_CTL_ADD, q[0], &e));
    for (int i = 0; i < 2; i++) {
        CHECK(write(p[1], "x", 1) == 1 && splice(p[0], NULL, q[1], NULL, 1, 0) == 1);
        CHECK(epoll_wait(ep, &out, 1, 1000) == 1 && out.data.fd == 2 && !epoll_wait(ep, &out, 1, 0));
    }

    // A pidfd reports the exit once.
    int hold[2];
    CHECK(!pipe(hold));
    pid_t pid = fork();
    if (!pid) {
        char x;
        close(hold[1]);
        _exit(read(hold[0], &x, 1) != 0);
    }
    int fd = syscall(434, pid, 0);
    e.data.fd = 3;
    CHECK(pid > 0 && fd >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e) && !epoll_wait(ep, &out, 1, 0));
    close(hold[1]);
    CHECK(epoll_wait(ep, &out, 1, 2000) == 1 && out.data.fd == 3 && !epoll_wait(ep, &out, 1, 0));
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && !status);
    close(fd); close(hold[0]); close(p[0]); close(p[1]); close(q[0]); close(q[1]); close(ep);
    return 0;
}

int main(void)
{
    struct ring r;
    CHECK(!ring_open(&r, 8, 0, 0) && !reads(&r) && !edges(&r));
    ring_close(&r);
    puts("anonring ok");
    return 0;
}
