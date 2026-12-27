// main synchronizes with real queue membership before interrupting a group.
// Check foreground-only termination, orphan errors and background stops.
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { dprintf(2, "jobs %d errno %d\n", __LINE__, errno); return 1; } } while (0)

static volatile sig_atomic_t caught;
static void record(int sig) { caught = sig; }

static int queued(int c)
{
    for (int i = 0; i < 500; i++) {
        if (syscall(10001, c) == 1)
            return 1;
        usleep(1000);
    }
    return 0;
}

static int background(int writing)
{
    int c = fork(), s;
    CHECK(c >= 0);
    if (!c) {
        CHECK(!setpgid(0,0));
        char b;
        int sig = writing ? SIGTTOU : SIGTTIN;
        sigset_t mask;
        sigemptyset(&mask);
        sigaddset(&mask, sig);
        CHECK(!sigprocmask(SIG_BLOCK, &mask, NULL));
        CHECK((writing ? write(1, "no", 2) : read(0, &b, 1)) == -1 && errno == EIO);
        CHECK(!sigprocmask(SIG_UNBLOCK, &mask, NULL));
        CHECK(signal(sig, SIG_IGN) != SIG_ERR);
        CHECK((writing ? write(1, "no", 2) : read(0, &b, 1)) == -1 && errno == EIO);
        struct sigaction act = {.sa_handler = record};
        CHECK(!sigaction(sig, &act, NULL));
        int result = writing ? write(1, "no", 2) : read(0, &b, 1);
        CHECK(result == -1 && errno == EINTR && caught == sig);
        CHECK(!sigaction(sig, &(struct sigaction){.sa_handler = SIG_DFL}, NULL));
        if (writing)
            write(1, "no", 2);
        else
            read(0, &b, 1);
        _exit(9);
    }
    CHECK(waitpid(c, &s, WUNTRACED) == c && WIFSTOPPED(s));
    CHECK(WSTOPSIG(s) == (writing ? SIGTTOU : SIGTTIN));
    CHECK(!kill(c, SIGSEGV) && waitpid(c, &s, 0) == c && WTERMSIG(s) == SIGSEGV);
    return 0;
}

int main(void)
{
    struct termios a;
    CHECK(!tcgetattr(0, &a));
    a.c_lflag &= ~ECHO;
    CHECK(!tcsetattr(0, TCSANOW, &a));
    long base = syscall(10000);
    int p[2], c[2], s;
    CHECK(!pipe(p));
    char b;
    for (int i = 0; i < 2; i++) {
        c[i] = fork();
        CHECK(c[i] >= 0);
        if (!c[i]) {
            CHECK(read(p[0], &b, 1) == 1);
            read(0, &b, 1);
            _exit(7);
        }
        CHECK(!setpgid(c[i], c[0]));
    }
    CHECK(!tcsetpgrp(0, c[0]) && tcgetpgrp(0) == c[0]);
    CHECK(write(p[1], "go", 2) == 2 && queued(c[0]) && queued(c[1]));
    CHECK(write(1, "interrupt?\n", 11) == 11);
    for (int i = 0; i < 2; i++)
        CHECK(waitpid(c[i], &s, 0) == c[i] && WIFSIGNALED(s) && WTERMSIG(s) == SIGINT);
    CHECK(!tcsetpgrp(0, getpgrp()));
    CHECK(!close(p[0]) && !close(p[1]));
    // A later wake traverses the queue after both blocked tasks have gone.
    CHECK(write(1, "alive?\n", 7) == 7);
    CHECK(read(0, &b, 1) == 1 && b == '\n');
    CHECK(syscall(10000) == base);
    a.c_lflag |= TOSTOP;
    CHECK(!tcsetattr(0, TCSANOW, &a));
    int child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(!background(0) && !background(1));
        CHECK(!setpgid(0,0));
        CHECK(read(0, &b, 1) == -1 && errno == EIO);
        CHECK(write(1, "x", 1) == -1 && errno == EIO);
        _exit(0);
    }
    CHECK(waitpid(child, &s, 0) == child && !s);
    puts("jobs ok");
}
