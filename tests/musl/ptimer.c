// POSIX timers: delivery, values, overrun, thread targets, CPU clocks, busy
// standard signals and cleanup across fork, exec and exit.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("ptimer line %d errno %d\n", __LINE__, errno); return 1; } } while (0)
#define MS(n) {(n) / 1000, (n) % 1000 * 1000000L}
static sem_t done;
static void notify(union sigval v) { if (v.sival_int == 77) sem_post(&done); }
static long now(clockid_t c) { struct timespec t; clock_gettime(c, &t); return t.tv_sec * 1000L + t.tv_nsec / 1000000; }

static int raw(clockid_t clock, int how, int signo, int tid, int *id)
{
    struct { union sigval value; int signo, notify, tid, pad[11]; } e = {{42}, signo, how, tid, {0}};
    return syscall(SYS_timer_create, clock, &e, id);
}

static void *target(void *arg)
{
    int id;
    siginfo_t info;
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    struct itimerspec soon = {{0, 0}, MS(30)};
    if (raw(CLOCK_MONOTONIC, SIGEV_THREAD_ID, SIGUSR2, gettid(), &id) ||
        syscall(SYS_timer_settime, id, 0, &soon, NULL) || sigwaitinfo(&set, &info) != SIGUSR2 ||
        info.si_code != SI_TIMER || info.si_value.sival_int != 42 || info.si_timerid != id ||
        syscall(SYS_timer_delete, id))
        return NULL;
    return arg;
}

int main(int argc, char **argv)
{
    int id, second;
    if (argc == 2 && !strcmp(argv[0], "timers gone")) { // exec dropped the timers, so this ID is free again
        CHECK(syscall(SYS_timer_delete, atoi(argv[1])) < 0 && errno == EINVAL);
        return 0;
    }
    sigset_t set, old;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigaddset(&set, SIGUSR2);
    sigaddset(&set, SIGRTMIN);
    sigaddset(&set, SIGALRM);
    sigprocmask(SIG_BLOCK, &set, &old);
    siginfo_t info;
    struct timespec limit = MS(5000), pause = MS(105);
    struct itimerspec spec = {{0, 0}, MS(120)}, left;

    CHECK(!raw(CLOCK_MONOTONIC, SIGEV_SIGNAL, SIGRTMIN, 0, &id));
    long start = now(CLOCK_MONOTONIC);
    CHECK(!syscall(SYS_timer_settime, id, 0, &spec, NULL));
    CHECK(!syscall(SYS_timer_gettime, id, &left) && left.it_value.tv_nsec > 0 && left.it_value.tv_nsec <= 120000000);
    CHECK(sigtimedwait(&set, &info, &limit) == SIGRTMIN && now(CLOCK_MONOTONIC) - start >= 119);
    CHECK(info.si_code == SI_TIMER && info.si_value.sival_int == 42 && !info.si_overrun);
    CHECK(!syscall(SYS_timer_gettime, id, &left) && !left.it_value.tv_nsec && !left.it_value.tv_sec);

    // An interval timer queues one signal and counts the rest.
    spec = (struct itimerspec){MS(5), MS(5)};
    CHECK(!syscall(SYS_timer_settime, id, 0, &spec, NULL));
    nanosleep(&pause, NULL);
    CHECK(sigtimedwait(&set, &info, &limit) == SIGRTMIN && info.si_overrun >= 15 && info.si_overrun < 2000);
    CHECK(syscall(SYS_timer_getoverrun, id) == info.si_overrun);
    spec = (struct itimerspec){MS(0), MS(0)};
    CHECK(!syscall(SYS_timer_settime, id, 0, &spec, &left) && left.it_interval.tv_nsec == 5000000);
    limit = (struct timespec)MS(0);
    while (sigtimedwait(&set, &info, &limit) > 0) {}
    nanosleep(&pause, NULL);
    CHECK(sigtimedwait(&set, &info, &limit) < 0 && errno == EAGAIN);
    limit = (struct timespec)MS(5000);

    // Two timers share one standard signal and both arrive.
    int seen = 0;
    CHECK(!raw(CLOCK_REALTIME, SIGEV_SIGNAL, SIGUSR1, 0, &second) && second != id);
    CHECK(!syscall(SYS_timer_delete, id) && !raw(CLOCK_BOOTTIME, SIGEV_SIGNAL, SIGUSR1, 0, &id));
    spec = (struct itimerspec){MS(0), MS(20)};
    CHECK(!syscall(SYS_timer_settime, id, 0, &spec, NULL) && !syscall(SYS_timer_settime, second, 0, &spec, NULL));
    nanosleep(&pause, NULL);
    for (int i = 0; i < 2; i++) {
        CHECK(sigtimedwait(&set, &info, &limit) == SIGUSR1);
        seen |= info.si_timerid == id ? 1 : info.si_timerid == second ? 2 : 4;
    }
    CHECK(seen == 3);

    // Absolute realtime in the past fires at once. NONE only counts down.
    spec = (struct itimerspec){MS(0), {1, 0}};
    CHECK(!syscall(SYS_timer_settime, second, TIMER_ABSTIME, &spec, NULL));
    CHECK(sigtimedwait(&set, &info, &limit) == SIGUSR1 && info.si_timerid == second);
    CHECK(!syscall(SYS_timer_delete, id) && !syscall(SYS_timer_delete, second));
    CHECK(!raw(CLOCK_MONOTONIC, SIGEV_NONE, 0, 0, &id));
    spec = (struct itimerspec){MS(0), MS(30)};
    CHECK(!syscall(SYS_timer_settime, id, 0, &spec, NULL));
    nanosleep(&pause, NULL);
    CHECK(!syscall(SYS_timer_gettime, id, &left) && !left.it_value.tv_nsec);
    CHECK(!syscall(SYS_timer_delete, id) && syscall(SYS_timer_delete, id) < 0 && errno == EINVAL);

    // A CPU timer only advances while the process computes.
    CHECK(!raw(CLOCK_PROCESS_CPUTIME_ID, SIGEV_SIGNAL, SIGUSR1, 0, &id));
    spec = (struct itimerspec){MS(0), MS(60)};
    CHECK(!syscall(SYS_timer_settime, id, 0, &spec, NULL));
    limit = (struct timespec)MS(150);
    CHECK(sigtimedwait(&set, &info, &limit) < 0 && errno == EAGAIN);
    for (start = now(CLOCK_PROCESS_CPUTIME_ID); now(CLOCK_PROCESS_CPUTIME_ID) - start < 90;) {}
    CHECK(sigtimedwait(&set, &info, &limit) == SIGUSR1);
    CHECK(!syscall(SYS_timer_delete, id));

    CHECK(raw(CLOCK_MONOTONIC, SIGEV_SIGNAL, 65, 0, &id) < 0 && errno == EINVAL);
    CHECK(raw(CLOCK_MONOTONIC, SIGEV_THREAD_ID, SIGUSR1, 1 << 20, &id) < 0 && errno == EINVAL);
    CHECK(raw(CLOCK_MONOTONIC_RAW, SIGEV_SIGNAL, SIGUSR1, 0, &id) < 0 && errno == EOPNOTSUPP);
    CHECK(syscall(SYS_timer_create, CLOCK_MONOTONIC, NULL, 8L) < 0 && errno == EFAULT);
    pthread_t t;
    void *result = NULL;
    CHECK(!pthread_create(&t, NULL, target, &t) && !pthread_join(t, &result) && result == &t);

    // SIGEV_THREAD through libc.
    timer_t timer;
    struct sigevent event = {.sigev_notify = SIGEV_THREAD, .sigev_notify_function = notify, .sigev_value.sival_int = 77};
    sem_init(&done, 0, 0);
    spec = (struct itimerspec){MS(20), MS(20)};
    CHECK(!timer_create(CLOCK_MONOTONIC, &event, &timer) && !timer_settime(timer, 0, &spec, NULL));
    for (int i = 0; i < 3; i++)
        CHECK(!sem_wait(&done));
    CHECK(!timer_delete(timer));

    // Neither fork nor exec keeps a timer.
    CHECK(!raw(CLOCK_MONOTONIC, SIGEV_SIGNAL, SIGUSR1, 0, &id));
    pid_t pid = fork();
    int status;
    if (!pid)
        _exit(syscall(SYS_timer_delete, id) == 0 || errno != EINVAL);
    CHECK(waitpid(pid, &status, 0) == pid && !status);
    pid = fork();
    if (!pid) {
        char text[16];
        spec = (struct itimerspec){MS(1), MS(1)};
        signal(SIGUSR1, SIG_DFL);
        if (raw(CLOCK_MONOTONIC, SIGEV_SIGNAL, SIGUSR1, 0, &id) || syscall(SYS_timer_settime, id, 0, &spec, NULL))
            _exit(9);
        snprintf(text, sizeof text, "%d", id);
        execl("/proc/self/exe", "timers gone", text, NULL);
        _exit(8);
    }
    CHECK(waitpid(pid, &status, 0) == pid && !status);
    long pages = 0;
    for (int round = 0; round < 40; round++) {
        if (round == 10)
            pages = syscall(10005);
        pid = fork();
        if (!pid) {
            for (int i = 0; i < 20; i++)
                if (raw(CLOCK_MONOTONIC, SIGEV_SIGNAL, SIGUSR1, 0, &id))
                    _exit(1);
            _exit(0);
        }
        CHECK(waitpid(pid, &status, 0) == pid && !status);
    }
    CHECK(syscall(10005) == pages);
    puts("ptimer ok");
    return 0;
}
