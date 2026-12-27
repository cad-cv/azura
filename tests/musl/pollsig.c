// A descriptor that is ready when a signal wakes a sleeping poll wins, as on
// Linux. init depends on it to read a request before reaping its sender.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile sig_atomic_t hits;

static void hit(int sig)
{
    (void)sig;
    hits++;
}

static int wait_for(int kind, int fd, const sigset_t *mask)
{
    if (kind == 0) {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(fd, &set);
        int n = pselect(fd + 1, &set, NULL, NULL, NULL, mask);
        return n == 1 ? FD_ISSET(fd, &set) : n;
    }
    if (kind == 1) {
        struct pollfd p = {fd, POLLIN, 0};
        int n = ppoll(&p, 1, NULL, mask);
        return n == 1 ? p.revents == POLLIN : n;
    }
    struct epoll_event e = {.events = EPOLLIN, .data.fd = fd};
    int ep = epoll_create1(0);
    assert(ep >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e));
    int n = epoll_pwait(ep, &e, 1, -1, mask);
    int error = errno;
    assert(!close(ep));
    errno = error;
    return n;
}

// The data is always written before the signal is sent, so EINTR would be
// wrong however the two processes are scheduled.
static void attempt(int kind, int data, int masked)
{
    int p[2], up[2], status;
    assert(!pipe(p) && !pipe(up));
    pid_t pid = fork();
    if (!pid) {
        struct sigaction sa = {.sa_handler = hit};
        sigset_t empty, blocked, now;
        sigemptyset(&empty);
        sigemptyset(&blocked);
        sigaddset(&blocked, SIGUSR1);
        assert(!sigaction(SIGUSR1, &sa, NULL));
        assert(!masked || !sigprocmask(SIG_BLOCK, &blocked, NULL));
        assert(write(up[1], "u", 1) == 1);
        int n = wait_for(kind, p[0], masked ? &empty : NULL);
        if (!data) {
            assert(n == -1 && errno == EINTR && hits == 1);
            _exit(0);
        }
        assert(n == 1);
        // The original mask is back, so a blocked signal must stay pending.
        do
            assert(!sigpending(&now));
        while (masked ? !sigismember(&now, SIGUSR1) : !hits);
        assert(hits == !masked);
        assert(!sigprocmask(SIG_SETMASK, &empty, NULL) && hits == 1);
        _exit(0);
    }
    char c;
    assert(pid > 0 && read(up[0], &c, 1) == 1);
    // Signal only a child that sleeps in the call, or EINTR could be missed.
    while (syscall(10001, pid) != 1)
        usleep(1000);
    assert(!data || write(p[1], "d", 1) == 1);
    assert(!kill(pid, SIGUSR1));
    assert(waitpid(pid, &status, 0) == pid && !status);
    assert(!close(p[0]) && !close(p[1]) && !close(up[0]) && !close(up[1]));
}

int main(void)
{
    for (int kind = 0; kind < 3; kind++)
        for (int data = 0; data < 2; data++)
            for (int masked = 0; masked < 2; masked++)
                attempt(kind, data, masked);
    puts("pollsig ok");
    return 0;
}
