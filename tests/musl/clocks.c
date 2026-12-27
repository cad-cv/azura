// Clock IDs, CPU clocks, clock_settime against sleeping and monotonic time,
// and ITIMER_VIRTUAL and ITIMER_PROF.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("clocks line %d errno %d\n", __LINE__, errno); return 1; } } while (0)
static volatile sig_atomic_t hits;
static void hit(int sig) { (void)sig; hits++; }
static long ns(clockid_t c)
{
    struct timespec ts;
    return syscall(SYS_clock_gettime, c, &ts) ? -1 : ts.tv_sec * 1000000000L + ts.tv_nsec;
}
static void spin(long amount)
{
    for (long start = ns(CLOCK_THREAD_CPUTIME_ID); ns(CLOCK_THREAD_CPUTIME_ID) - start < amount;)
        for (volatile int i = 0; i < 20000; i++) {}
}
static void *thread(void *arg) { spin(60000000); *(long *)arg = ns(CLOCK_THREAD_CPUTIME_ID); return NULL; }

static int sleeper(int seconds, int set)
{
    // An absolute realtime sleep ends when the clock is set past it.
    struct timespec now, until;
    clock_gettime(CLOCK_REALTIME, &now);
    until = now;
    until.tv_sec += seconds;
    long start = ns(CLOCK_MONOTONIC);
    pid_t pid = fork();
    if (!pid)
        _exit(clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, &until, NULL));
    usleep(50000);
    now.tv_sec += set;
    CHECK(!clock_settime(CLOCK_REALTIME, &now));
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && !status);
    long took = ns(CLOCK_MONOTONIC) - start;
    CHECK(took > 40000000 && took < 5000000000);
    return 0;
}

int main(void)
{
    const int ids[] = {CLOCK_MONOTONIC_RAW, CLOCK_MONOTONIC_COARSE, CLOCK_BOOTTIME};
    for (int i = 0; i < 3; i++) {
        long a = ns(CLOCK_MONOTONIC), b = ns(ids[i]), c = ns(CLOCK_MONOTONIC);
        CHECK(a <= b && b <= c);
    }
    CHECK(ns(CLOCK_REALTIME) <= ns(CLOCK_TAI) && ns(10) < 0 && errno == EINVAL && ns(12) < 0);
    struct timespec ts = {0, 1};
    CHECK(clock_nanosleep(CLOCK_MONOTONIC_RAW, 0, &ts, NULL) == EOPNOTSUPP);
    CHECK(clock_nanosleep(CLOCK_THREAD_CPUTIME_ID, 0, &ts, NULL) == EINVAL);
    CHECK(!clock_nanosleep(CLOCK_BOOTTIME, 0, &ts, NULL));
    struct timeval tv;
    CHECK(!syscall(SYS_gettimeofday, &tv, NULL) && labs(tv.tv_sec - time(NULL)) <= 1);

    long cpu = ns(CLOCK_PROCESS_CPUTIME_ID), wall = ns(CLOCK_MONOTONIC);
    usleep(100000);
    CHECK(ns(CLOCK_PROCESS_CPUTIME_ID) - cpu < 60000000 && ns(CLOCK_MONOTONIC) - wall >= 100000000);
    pthread_t t;
    long other = 0;
    CHECK(!pthread_create(&t, NULL, thread, &other));
    clockid_t id;
    CHECK(!pthread_getcpuclockid(t, &id) && id < 0);
    CHECK(ns(id) >= 0);
    long own = ns(CLOCK_THREAD_CPUTIME_ID);
    pthread_join(t, NULL);
    CHECK(other >= 60000000 && ns(CLOCK_PROCESS_CPUTIME_ID) - cpu >= 60000000);
    CHECK(ns(CLOCK_THREAD_CPUTIME_ID) - own < 50000000);
    CHECK(!clock_getcpuclockid(getpid(), &id) && ns(id) >= 60000000);
    CHECK(ns((~99999U << 3) | 2) < 0 && errno == EINVAL);

    // Setting realtime leaves monotonic time and relative sleeps alone.
    struct timespec real, set;
    CHECK(!clock_gettime(CLOCK_REALTIME, &real));
    long mono = ns(CLOCK_MONOTONIC);
    set = (struct timespec){1000000000, 5};
    CHECK(!clock_settime(CLOCK_REALTIME, &set) && time(NULL) - 1000000000 <= 1);
    CHECK(ns(CLOCK_MONOTONIC) - mono < 1000000000);
    set.tv_nsec = 1000000000;
    CHECK(clock_settime(CLOCK_REALTIME, &set) < 0 && errno == EINVAL);
    CHECK(clock_settime(CLOCK_MONOTONIC, &real) < 0 && errno == EINVAL);
    set = (struct timespec){0, 0};
    CHECK(clock_settime(CLOCK_REALTIME, &set) < 0 && errno == EINVAL);
    CHECK(syscall(SYS_clock_settime, 0, 8L) < 0 && errno == EFAULT);
    tv = (struct timeval){1500000000, 250000};
    CHECK(!syscall(SYS_settimeofday, &tv, NULL) && time(NULL) - 1500000000 <= 1);
    tv.tv_usec = 1000000;
    CHECK(syscall(SYS_settimeofday, &tv, NULL) < 0 && errno == EINVAL);
    CHECK(!sleeper(1000, 1001));
    pid_t pid = fork();
    if (!pid) {
        setuid(1000);
        _exit(clock_settime(CLOCK_REALTIME, &real) == 0 || errno != EPERM);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && !status);

    // Setting the clock cancels a timerfd that asked for it.
    int fd = timerfd_create(CLOCK_REALTIME, TFD_NONBLOCK);
    struct itimerspec far = {.it_value = {time(NULL) + 1000, 0}};
    uint64_t n;
    CHECK(fd >= 0 && !timerfd_settime(fd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &far, NULL));
    CHECK(!clock_settime(CLOCK_REALTIME, &real));
    struct pollfd p = {fd, POLLIN, 0};
    CHECK(poll(&p, 1, 0) == 1 && read(fd, &n, 8) < 0 && errno == ECANCELED);
    close(fd);

    signal(SIGVTALRM, hit);
    signal(SIGPROF, hit);
    struct itimerval it = {{0, 0}, {0, 50000}}, left;
    for (int which = ITIMER_VIRTUAL; which <= ITIMER_PROF; which++) {
        hits = 0;
        CHECK(!setitimer(which, &it, NULL));
        usleep(150000);
        CHECK(!hits && !getitimer(which, &left) && left.it_value.tv_usec > 0 && left.it_value.tv_usec <= 50000);
        for (long start = ns(CLOCK_MONOTONIC); !hits && ns(CLOCK_MONOTONIC) - start < 10000000000;)
            for (volatile int i = 0; i < 20000; i++) {}
        CHECK(hits == 1 && !getitimer(which, &left) && !left.it_value.tv_usec);
    }
    CHECK(setitimer(3, &it, NULL) < 0 && errno == EINVAL);
    puts("clocks ok");
    return 0;
}
