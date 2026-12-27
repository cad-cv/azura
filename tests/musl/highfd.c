// Stress high descriptors, inherited flags and lowered limits.
// main self-execs with one high descriptor marked close-on-exec.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <unistd.h>
int main(int argc, char **argv)
{
    if (argc == 1) {
        assert(fcntl(1023, F_GETFD) == 0 && fcntl(1001, F_GETFD) < 0 && errno == EBADF);
        return 0;
    }
    assert(!strcmp(argv[0], "program"));
    assert(open("/dev/fb0", O_RDWR) < 0 && errno == ENODEV);
    static struct pollfd f[1024];
    memset(f, 0, sizeof f); // touch it before counting
    for (volatile char *p = (char *)&p - 32768; p < (char *)&p; p += 4096)
        *p = 0;
    long base = syscall(10000);
    struct rlimit lim;
    assert(!getrlimit(RLIMIT_NOFILE, &lim) && lim.rlim_cur == 1024 && lim.rlim_max == 1024);
    for (int i = 3; i < 1003; i++)
        assert(open("/dev/null", O_RDONLY) == i);
    int p[2];
    assert(!pipe(p) && dup2(p[0], 1023) == 1023);
    char path[64];
    char link[64];
    snprintf(link, sizeof link, "/proc/%d/fd/1023", getpid());
    assert(readlink(link, path, sizeof path) > 0);
    assert(!fcntl(1001, F_SETFD, FD_CLOEXEC));
    int child = fork(), status;
    assert(child >= 0);
    if (!child) {
        execl("/bin/highfd", "again", NULL);
        _exit(127);
    }
    assert(waitpid(child, &status, 0) == child && !status);
    int ep = epoll_create1(0);
    struct epoll_event e = {.events = EPOLLIN, .data.fd = 1023};
    assert(!epoll_ctl(ep, EPOLL_CTL_ADD, 1023, &e));
    assert(write(p[1], "!", 1) == 1 && epoll_wait(ep, &e, 1, 0) == 1 && e.data.fd == 1023);
    fd_set set;
    FD_ZERO(&set);
    FD_SET(1023, &set);
    assert(select(1024, &set, NULL, NULL, NULL) == 1 && FD_ISSET(1023, &set));
    for (int i = 0; i < 1024; i++)
        f[i].fd = -1;
    f[1023] = (struct pollfd){1023, POLLIN, 0};
    assert(poll(f, 1024, 0) == 1 && f[1023].revents == POLLIN);
    struct rlimit old;
    assert(!syscall(163, RLIMIT_NOFILE, &old) && old.rlim_cur == 1024);
    assert(syscall(164, RLIMIT_NOFILE, NULL) == -1 && errno == EFAULT);
    assert(!syscall(164, RLIMIT_NOFILE, &(struct rlimit){1024, 1024}));
    assert(!prlimit(0, RLIMIT_NOFILE, &(struct rlimit){3, 16}, &old) && old.rlim_cur == 1024);
    assert(open("/dev/null", O_RDWR) < 0 && errno == EMFILE);
    assert(dup2(0, 1023) < 0 && errno == EBADF && fcntl(1023, F_GETFD) == 0);
    assert(!setrlimit(RLIMIT_NOFILE, &old)); // CAP_SYS_RESOURCE
    assert(setrlimit(RLIMIT_NOFILE, &(struct rlimit){2048, 2048}) < 0 && errno == EPERM);
    for (int i = 3; i <= ep; i++)
        assert(!close(i));
    assert(!close(1023) && syscall(10000) == base);
    puts("highfd ok");
}
