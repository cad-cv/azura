// Compare ppoll revents and pselect6 bit counts for timer expiry,
// a delayed writer, EOF, descriptor errors and always-ready devices.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const struct timespec zero, delay = {0, 30000000};
static sigset_t mask;
static long now(void)
{
    struct timespec ts;
    assert(!clock_gettime(CLOCK_MONOTONIC, &ts));
    return ts.tv_sec * 1000000000L + ts.tv_nsec;
}

static int wait_read(int fd, int select, const struct timespec *ts, int want)
{
    if (select) {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(fd, &set);
        int n = pselect(fd + 1, &set, NULL, NULL, ts, &mask);
        assert(n == !!want && FD_ISSET(fd, &set) == !!want);
        return n;
    }
    struct pollfd f = {fd, POLLIN, -1};
    int n = ppoll(&f, 1, ts, &mask);
    assert(n == !!want && f.revents == want);
    return n;
}

static void delayed(int select)
{
    int p[2], status;
    assert(!pipe(p));
    wait_read(p[0], select, &zero, 0);
    long start = now();
    wait_read(p[0], select, &delay, 0);
    long elapsed = now() - start;
    assert(elapsed >= 29000000 && elapsed < 200000000);
    int pid = fork();
    assert(pid >= 0);
    if (!pid) {
        assert(!close(p[0]));
        int extra = dup(p[1]);
        assert(extra >= 0 && !close(p[1]));
        nanosleep(&delay, NULL);
        assert(write(extra, "z", 1) == 1);
        nanosleep(&delay, NULL);
        _exit(0);
    }
    assert(!close(p[1]));
    struct timespec limit = {1, 0};
    start = now();
    wait_read(p[0], select, &limit, POLLIN);
    elapsed = now() - start;
    assert(elapsed >= 20000000 && elapsed < 300000000);
    char c;
    assert(read(p[0], &c, 1) == 1 && c == 'z');
    wait_read(p[0], select, NULL, POLLHUP);
    assert(!read(p[0], &c, 1) && !close(p[0]));
    assert(waitpid(pid, &status, 0) == pid && !status);
}

int main(void)
{
    sigemptyset(&mask);
    delayed(0);
    delayed(1);
    int p[2];
    assert(!pipe(p));
    int both = POLLIN | POLLOUT;
    struct pollfd f[] = {{p[0], both, 0}, {p[1], both, 0}, {-1, both, 1}, {70, 0, 0},
        {open("/dev/null", O_RDWR), both, 0}, {open("/dev/zero", O_RDWR), both, 0},
        {open("/bad", O_RDONLY), both, 0}, {1, both, 0}};
    assert(ppoll(f, 8, &zero, NULL) == 6);
    assert(!f[0].revents && f[1].revents == POLLOUT && !f[2].revents);
    assert(f[3].revents == POLLNVAL && f[7].revents == POLLOUT);
    for (int i = 4; i <= 6; i++)
        assert(f[i].revents == both);
    fd_set r, w;
    FD_ZERO(&r);
    FD_SET(f[4].fd, &r);
    w = r;
    assert(pselect(64, &r, &w, NULL, &zero, NULL) == 2);
    FD_SET(63, &r);
    assert(pselect(64, &r, NULL, NULL, &zero, NULL) == -1 && errno == EBADF);
    static char data[65536];
    assert(write(p[1], data, sizeof data) == sizeof data);
    assert(ppoll(f, 2, &zero, NULL) == 1 && f[0].revents == POLLIN && !f[1].revents);
    assert(!close(p[1]));
    wait_read(p[0], 0, &zero, POLLIN | POLLHUP);
    assert(!close(p[0]) && !pipe(p) && !close(p[0]));
    assert(ppoll(f + 1, 1, NULL, NULL) == 1 && f[1].revents == (POLLOUT | POLLERR));
    puts("readiness ok");
}
