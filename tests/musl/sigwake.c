// A signal that meets a sleeper just as it is woken: the child writes, exits
// and so sends SIGCHLD to a parent in read or ppoll. The call gives its result
// or EINTR, never another number, and no output of the child is lost. Shells
// read $(...) this way. Several CPUs are needed to hit the moment.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("sigwake line %d round %ld result %ld errno %d\n", __LINE__, n, r, errno); return 1; } } while (0)
static volatile sig_atomic_t hits;
static void hit(int sig) { (void)sig; hits++; }

int main(void)
{
    long n = 0, r = 0;
    struct timespec now, end;
    struct sigaction act = {.sa_handler = hit}; // without SA_RESTART
    CHECK(!sigaction(SIGCHLD, &act, NULL));
    clock_gettime(CLOCK_MONOTONIC, &end);
    end.tv_sec += 5;
    do {
        int p[2], status;
        char want[32], got[32];
        int len = snprintf(want, sizeof want, "%ld", n);
        CHECK(!pipe(p));
        pid_t pid = fork();
        if (!pid)
            _exit(write(p[1], want, len) != len);
        CHECK(pid > 0 && !close(p[1]));
        if (n % 2) {
            struct pollfd f = {p[0], POLLIN, 0};
            while ((r = ppoll(&f, 1, NULL, NULL)) == -1 && errno == EINTR) {}
            CHECK(r == 1 && (f.revents & POLLIN));
        }
        while ((r = read(p[0], got, sizeof got)) == -1 && errno == EINTR) {}
        CHECK(r == len && !memcmp(got, want, len));
        while ((r = read(p[0], got, sizeof got)) == -1 && errno == EINTR) {}
        CHECK(!r && !close(p[0]));
        while ((r = waitpid(pid, &status, 0)) == -1 && errno == EINTR) {}
        CHECK(r == pid && !status);
        clock_gettime(CLOCK_MONOTONIC, &now);
        n++;
    } while (now.tv_sec < end.tv_sec);
    CHECK(hits > 0);
    puts("sigwake ok");
    return 0;
}
