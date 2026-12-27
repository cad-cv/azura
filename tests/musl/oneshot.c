// Sleeps, timeouts and timers end at their time and not at the next 100 Hz
// tick. The best of several tries counts, since the host may be busy. None may
// end early, and idle CPUs without a tick still account for their time.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("oneshot failed %d errno=%d\n", __LINE__, errno); exit(1); } } while (0)
#define FUTEX_WAIT_PRIVATE 128
#define SHORT 300000L // ns
#define SOON 5000000L // half a tick

static long now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000000L + ts.tv_nsec;
}

static volatile sig_atomic_t alarms;
static void count(int sig) { (void)sig; alarms++; }

static void nap(void) { nanosleep(&(struct timespec){0, SHORT}, 0); }
static void polled(void) { CHECK(ppoll(0, 0, &(struct timespec){0, SHORT}, 0) == 0); }
static void futex(void)
{
    static int word;
    CHECK(syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, 0, &(struct timespec){0, SHORT}, 0, 0) == -1 && errno == ETIMEDOUT);
}
static void awaited(void)
{
    sigset_t none;
    sigemptyset(&none);
    CHECK(sigtimedwait(&none, 0, &(struct timespec){0, SHORT}) == -1 && errno == EAGAIN);
}
static void timerfd(void)
{
    uint64_t n;
    int fd = timerfd_create(CLOCK_REALTIME, 0), ep = epoll_create1(0);
    struct epoll_event e = {.events = EPOLLIN};
    struct itimerspec spec = {.it_value = {0, SHORT}};
    CHECK(fd >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e) && !timerfd_settime(fd, 0, &spec, 0));
    CHECK(epoll_wait(ep, &e, 1, 5000) == 1 && read(fd, &n, 8) == 8 && n == 1);
    close(fd);
    close(ep);
}
static void posix(void)
{
    timer_t id;
    struct itimerspec spec = {.it_value = {0, SHORT}};
    struct sigevent event = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGALRM};
    int before = alarms;
    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, SIGALRM);
    sigprocmask(SIG_BLOCK, &block, &old);
    CHECK(!timer_create(CLOCK_MONOTONIC, &event, &id) && !timer_settime(id, 0, &spec, 0));
    while (alarms == before)
        sigsuspend(&old);
    CHECK(!timer_delete(id));
    sigprocmask(SIG_SETMASK, &old, 0);
}

static void precise(void (*wait)(void), int line)
{
    long best = 1L << 60;
    for (int i = 0; i < 40 && best > SOON; i++) {
        long start = now();
        wait();
        long took = now() - start;
        if (took < SHORT)
            printf("line %d early %ld\n", line, took), exit(1);
        best = took < best ? took : best;
    }
    if (best > SOON)
        printf("line %d best %ld\n", line, best), exit(1);
}

static long idle(void)
{
    long user, nice, system, value;
    FILE *f = fopen("/proc/stat", "r");
    CHECK(f && fscanf(f, "cpu %ld %ld %ld %ld", &user, &nice, &system, &value) == 4);
    fclose(f);
    return value;
}

int main(void)
{
    signal(SIGALRM, count);
    precise(nap, __LINE__);
    precise(polled, __LINE__);
    precise(futex, __LINE__);
    precise(awaited, __LINE__);
    precise(timerfd, __LINE__);
    precise(posix, __LINE__);

    // Each period counts, also with an earlier deadline of someone else.
    struct itimerval every = {{0, 1000}, {0, 1000}}, off = {0};
    long start = now();
    alarms = 0;
    CHECK(!setitimer(ITIMER_REAL, &every, 0));
    while (alarms < 100)
        nap();
    CHECK(!setitimer(ITIMER_REAL, &off, 0) && now() - start >= 99000000);

    // A period of one nanosecond leaves time for everybody else.
    int fd = timerfd_create(CLOCK_MONOTONIC, 0);
    struct itimerspec spec = {{0, 1}, {0, 1}};
    uint64_t n;
    CHECK(fd >= 0 && !timerfd_settime(fd, 0, &spec, 0));
    for (int i = 0; i < 20; i++)
        nap();
    CHECK(read(fd, &n, 8) == 8 && n > 1000000);
    close(fd);

    // A deadline beyond the end of time, ended by a signal.
    ualarm(20000, 0);
    CHECK(ppoll(0, 0, &(struct timespec){INT64_MAX, 0}, 0) == -1 && errno == EINTR);

    long before = idle();
    start = now();
    usleep(500000);
    long gained = idle() - before, passed = (now() - start) / 10000000;
    CHECK(gained >= passed / 2 && gained <= passed * sysconf(_SC_NPROCESSORS_ONLN) + 10);
    puts("oneshot ok");
    return 0;
}
