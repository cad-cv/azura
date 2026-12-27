// timerfd and signalfd through read, poll, select and epoll, with blocking
// readers, signals, dup and fork.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sys/signalfd.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("timersig line %d errno %d\n", __LINE__, errno); return 1; } } while (0)
#define MS(n) {(n) / 1000, (n) % 1000 * 1000000L}
static void nothing(int sig) { (void)sig; }

static int timers(void)
{
    uint64_t n;
    char link[64] = {0}, path[64];
    int fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
    CHECK(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC);
    snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
    CHECK(readlink(path, link, sizeof link) > 0 && !strcmp(link, "anon_inode:[timerfd]"));
    CHECK(timerfd_create(CLOCK_MONOTONIC, 1) < 0 && errno == EINVAL);
    CHECK(timerfd_create(CLOCK_PROCESS_CPUTIME_ID, 0) < 0 && errno == EINVAL);
    struct itimerspec spec = {{0, 0}, MS(60)}, left;
    CHECK(timerfd_settime(0, 0, &spec, NULL) < 0 && errno == EINVAL);
    CHECK(read(fd, &n, 4) < 0 && errno == EINVAL && write(fd, &n, 8) < 0 && errno == EINVAL);
    CHECK(!timerfd_settime(fd, 0, &spec, NULL));
    CHECK(!timerfd_gettime(fd, &left) && left.it_value.tv_nsec > 0 && left.it_value.tv_nsec <= 60000000);
    CHECK(read(fd, &n, 8) == 8 && n == 1);
    struct pollfd p = {fd, POLLIN | POLLOUT, 0};
    CHECK(!poll(&p, 1, 0));
    spec = (struct itimerspec){MS(10), MS(10)};
    CHECK(!timerfd_settime(fd, 0, &spec, NULL));
    CHECK(poll(&p, 1, 5000) == 1 && p.revents == POLLIN);
    usleep(100000);
    struct iovec v[] = {{&n, 3}, {(char *)&n + 3, 5}};
    CHECK(readv(fd, v, 2) == 8 && n >= 8 && n < 500);
    fd_set set;
    FD_ZERO(&set);
    FD_SET(fd, &set);
    CHECK(select(fd + 1, &set, NULL, NULL, NULL) == 1);
    int ep = epoll_create1(0);
    struct epoll_event e = {.events = EPOLLIN | EPOLLET, .data.u64 = 9};
    CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e));
    for (int i = 0; i < 3; i++) // a new edge for each expiration, without a read
        CHECK(epoll_wait(ep, &e, 1, 5000) == 1 && e.data.u64 == 9);
    spec = (struct itimerspec){MS(0), MS(0)};
    CHECK(!timerfd_settime(fd, 0, &spec, &left) && left.it_interval.tv_nsec == 10000000);
    fcntl(fd, F_SETFL, O_NONBLOCK);
    CHECK(read(fd, &n, 8) < 0 && errno == EAGAIN);
    fcntl(fd, F_SETFL, 0);

    // A handler interrupts a blocked read, dup shares the timer.
    struct sigaction act = {.sa_handler = nothing};
    sigaction(SIGALRM, &act, NULL);
    alarm(1);
    CHECK(read(fd, &n, 8) < 0 && errno == EINTR);
    int copy = dup(fd);
    clock_gettime(CLOCK_MONOTONIC, &spec.it_value);
    spec.it_value.tv_sec--;
    CHECK(!timerfd_settime(copy, TFD_TIMER_ABSTIME, &spec, NULL) && read(fd, &n, 8) == 8 && n == 1);
    pid_t pid = fork();
    if (!pid) {
        usleep(50000);
        spec = (struct itimerspec){MS(0), MS(20)};
        _exit(timerfd_settime(fd, 0, &spec, NULL) != 0);
    }
    CHECK(read(copy, &n, 8) == 8 && n == 1 && wait(NULL) == pid);
    close(fd);
    close(copy);
    close(ep);
    return 0;
}

static int signals(void)
{
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigaddset(&set, SIGCHLD);
    sigaddset(&set, SIGRTMIN + 1);
    int early = signalfd(-1, &set, SFD_NONBLOCK);
    sigprocmask(SIG_BLOCK, &set, NULL);
    struct signalfd_siginfo s[4];
    CHECK(early >= 0 && read(early, s, sizeof s) < 0 && errno == EAGAIN);
    CHECK(read(early, s, 127) < 0 && errno == EINVAL);
    CHECK(syscall(SYS_signalfd4, -1, &set, 4, 0) < 0 && errno == EINVAL);
    CHECK(signalfd(0, &set, 0) < 0 && errno == EINVAL);
    int ep = epoll_create1(0);
    struct epoll_event e = {.events = EPOLLIN};
    CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, early, &e) && !epoll_wait(ep, &e, 1, 0));
    CHECK(!kill(getpid(), SIGUSR1) && epoll_wait(ep, &e, 1, 0) == 1);
    for (int i = 0; i < 2; i++)
        CHECK(!sigqueue(getpid(), SIGRTMIN + 1, (union sigval){.sival_int = 5 + i}));
    struct pollfd p = {early, POLLIN, 0};
    CHECK(poll(&p, 1, 0) == 1 && p.revents == POLLIN);
    CHECK(read(early, s, sizeof s) == 3 * sizeof *s);
    CHECK(s[0].ssi_signo == SIGUSR1 && s[0].ssi_pid == (unsigned)getpid() && s[0].ssi_code == SI_USER);
    CHECK(s[1].ssi_signo == (unsigned)SIGRTMIN + 1 && s[1].ssi_int == 5 && s[2].ssi_int == 6 && s[1].ssi_code == SI_QUEUE);
    CHECK(!poll(&p, 1, 0) && !epoll_wait(ep, &e, 1, 0));

    // A blocked reader and a blocked poller wake for a child's exit.
    fcntl(early, F_SETFL, 0);
    for (int i = 0; i < 2; i++) {
        pid_t pid = fork();
        if (!pid) {
            usleep(50000);
            _exit(7);
        }
        if (i)
            CHECK(poll(&p, 1, 5000) == 1);
        CHECK(read(early, s, sizeof s) == sizeof *s && s[0].ssi_signo == SIGCHLD);
        CHECK(s[0].ssi_pid == (unsigned)pid && s[0].ssi_status == 7 && s[0].ssi_code == CLD_EXITED);
        CHECK(waitpid(pid, NULL, 0) == pid);
    }
    // A POSIX timer reports its ID and value. A narrower mask hides others.
    timer_t timer;
    struct sigevent event = {.sigev_signo = SIGUSR1, .sigev_value.sival_int = 33};
    struct itimerspec soon = {{0, 0}, MS(20)};
    CHECK(!timer_create(CLOCK_MONOTONIC, &event, &timer) && !timer_settime(timer, 0, &soon, NULL));
    CHECK(read(early, s, sizeof s) == sizeof *s && s[0].ssi_code == SI_TIMER && s[0].ssi_int == 33);
    timer_delete(timer);
    sigdelset(&set, SIGUSR1);
    CHECK(signalfd(early, &set, 0) == early && !kill(getpid(), SIGUSR1) && !poll(&p, 1, 0));
    sigaddset(&set, SIGUSR1);
    CHECK(signalfd(early, &set, 0) == early && poll(&p, 1, 0) == 1);
    CHECK(read(early, s, sizeof s) == sizeof *s);
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    close(early);
    close(ep);
    return 0;
}

int main(void)
{
    long before = 0;
    for (int i = 0; i < 2; i++) {
        if (timers() || signals())
            return 1;
        if (i && syscall(10005) != before)
            return printf("timersig heap\n"), 1;
        before = syscall(10005);
    }
    puts("timersig ok");
    return 0;
}
