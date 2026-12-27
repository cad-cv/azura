// Unix98 pair lifecycle, raw and canonical streams and session signals.
// Drive a real interactive BusyBox ash through the master.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/syscall.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

static int master, slave;
static void pair(void)
{
    char name[32];
    master = posix_openpt(O_RDWR | O_NOCTTY);
    assert(master >= 0 && !grantpt(master) && !ptsname_r(master, name, sizeof name));
    assert(!strcmp(name, "/dev/pts/0"));
    assert(open(name, O_RDWR) < 0 && errno == EIO);
    assert(!unlockpt(master));
    slave = open(name, O_RDWR | O_NOCTTY);
    assert(slave >= 0 && isatty(slave));
}
static void discipline(void)
{
    char b[32];
    pair();
    assert(!fcntl(master, F_SETFL, O_NONBLOCK));
    assert(read(master, b, 1) < 0 && errno == EAGAIN);
    assert(write(master, "ab", 2) == 2);
    struct pollfd p[2] = {{slave, POLLIN, 0}, {master, POLLIN, 0}};
    assert(poll(p, 2, 0) == 1 && p[1].revents == POLLIN);
    assert(write(master, "\r", 1) == 1);
    assert(read(slave, b, 32) == 3 && !memcmp(b, "ab\n", 3));
    assert(read(master, b, 32) == 4 && !memcmp(b, "ab\r\n", 4));
    struct termios a;
    assert(!tcgetattr(slave, &a));
    cfmakeraw(&a);
    assert(!tcsetattr(slave, TCSANOW, &a));
    assert(write(master, "\003\r", 2) == 2 && read(slave, b, 32) == 2 && !memcmp(b, "\003\r", 2));
    assert(write(slave, "X\n", 2) == 2 && read(master, b, 32) == 2 && !memcmp(b, "X\n", 2));
    static char full[32768];
    int n = write(master, full, sizeof full);
    assert(n > 0 && write(master, "x", 1) < 0 && errno == EAGAIN);
    assert(read(slave, full, sizeof full) == n);
    close(slave);
    assert(poll(p + 1, 1, 0) == 1 && (p[1].revents & POLLHUP));
    close(master);
}

static atomic_int tid;
static void *reader(void *unused)
{
    (void)unused;
    tid = syscall(SYS_gettid);
    char c;
    assert(read(master, &c, 1) < 0 && errno == EBADF);
    return NULL;
}

static void reuse(void)
{
    pair();
    int copy = dup(master);
    pthread_t thread;
    assert(copy >= 0 && !pthread_create(&thread, NULL, reader, NULL));
    while (!tid || syscall(10001, tid) != 1)
        usleep(1000);
    assert(!close(master) && open("/dev/null", O_RDONLY) == master);
    assert(!pthread_join(thread, NULL));
    close(copy);
    close(slave);
    close(master);
}

static volatile sig_atomic_t resized;
static void caught(int sig)
{
    if (sig == SIGHUP)
        _exit(42);
    resized = 1;
}
static void session(void)
{
    close(master);
    assert(setsid() > 0 && !ioctl(slave, TIOCSCTTY, 0));
    int tty = open("/dev/tty", O_RDWR);
    assert(tty >= 0 && tcgetpgrp(tty) == getpid());
    close(tty);
}
static void jobs(void)
{
    pair();
    int c = fork(), status;
    assert(c >= 0);
    if (!c) {
        session();
        signal(SIGHUP, caught);
        signal(SIGWINCH, caught);
        int job = fork();
        assert(job >= 0);
        if (!job) {
            for (;;)
                pause();
        }
        assert(!setpgid(job, job) && !tcsetpgrp(slave, job));
        assert(write(slave, "Z", 1) == 1);
        assert(waitpid(job, &status, WUNTRACED) == job && WIFSTOPPED(status) &&
               WSTOPSIG(status) == SIGTSTP);
        assert(!tcsetpgrp(slave, getpid()));
        assert(!tcsetpgrp(slave, job) && !kill(-job, SIGCONT));
        assert(waitpid(job, &status, WCONTINUED) == job && WIFCONTINUED(status));
        assert(write(slave, "C", 1) == 1);
        assert(waitpid(job, &status, 0) == job && WIFSIGNALED(status) &&
               WTERMSIG(status) == SIGINT);
        assert(!tcsetpgrp(slave, getpid()) && write(slave, "W", 1) == 1);
        while (!resized)
            usleep(1000);
        struct winsize size;
        assert(!ioctl(slave, TIOCGWINSZ, &size) && size.ws_row == 37);
        assert(write(slave, "H", 1) == 1);
        for (;;)
            pause();
    }
    close(slave);
    char ch;
    for (const char *p = "ZCWH"; *p; p++) {
        do {
            assert(read(master, &ch, 1) == 1);
        } while (ch != *p);
        if (*p == 'Z')
            assert(write(master, "\032", 1) == 1);
        if (*p == 'C')
            assert(write(master, "\003", 1) == 1);
        if (*p == 'W')
            assert(!ioctl(master, TIOCSWINSZ, &(struct winsize){.ws_row = 37, .ws_col = 100}));
    }
    close(master);
    assert(waitpid(c, &status, 0) == c && status == (42 << 8));
}

static void shell(void)
{
    pair();
    int c = fork(), st;
    assert(c >= 0);
    if (!c) {
        session();
        for (int i = 0; i < 3; i++)
            assert(dup2(slave, i) == i);
        close(slave);
        execl("/bin/busybox", "ash", "-i", NULL);
        _exit(127);
    }
    close(slave);
    char b[4096] = {0};
    int n = 0, sent = 0;
    while (n < 4095) {
        int count = read(master, b + n, 4095 - n);
        if (count < 1)
            break;
        n += count;
        if (!sent && strstr(b, "# ")) {
            const char cmd[] = "echo PTY$((6*7))\nexit\n";
            assert(write(master, cmd, sizeof cmd - 1) == sizeof cmd - 1);
            sent = 1;
        }
    }
    assert(strstr(b, "PTY42") && waitpid(c, &st, 0) == c && !st);
    close(master);
}
int main(void)
{
    discipline(); // touches library and stack pages
    long base = syscall(10000);
    for (int i = 0; i < 32; i++)
        discipline();
    assert(syscall(10000) == base);
    int fd[64];
    for (int i = 0; i < 64; i++)
        assert((fd[i] = posix_openpt(O_RDWR)) >= 0);
    assert(open("/dev/ptmx", O_RDWR) < 0 && errno == ENOSPC);
    assert(posix_openpt(O_RDWR) < 0 && errno == EAGAIN);
    for (int i = 0; i < 64; i++)
        close(fd[i]);
    assert(syscall(10000) == base);
    reuse();
    jobs();
    shell();
    assert(syscall(10000) == base);
    puts("pty ok");
}
