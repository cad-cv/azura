// Exercise shared event counters, overflow and semaphore wakeups.
// Also checks epoll readiness and non-consuming failed transfers.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("eventfd line %d errno %d\n", __LINE__, errno); return 1; } } while (0)

int main(void)
{
    CHECK(eventfd(0, 2) == -1 && errno == EINVAL);
    int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    CHECK(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC);
    CHECK(fcntl(fd, F_GETFL) == (O_RDWR | O_NONBLOCK));
    struct stat st;
    CHECK(!fstat(fd, &st) && (st.st_mode & 0777) == 0600);
    char path[64], link[64] = {0};
    snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
    CHECK(readlink(path, link, sizeof link) > 0 && !strcmp(link, "anon_inode:[eventfd]"));
    struct pollfd p = {fd, POLLIN | POLLOUT, 0};
    CHECK(poll(&p, 1, 0) == 1 && p.revents == POLLOUT);
    eventfd_t n;
    CHECK(eventfd_read(fd, &n) < 0 && errno == EAGAIN);
    CHECK(write(fd, &n, 7) < 0 && errno == EINVAL);
    CHECK(eventfd_write(fd, UINT64_MAX) < 0 && errno == EINVAL);
    int ep = epoll_create1(0);
    struct epoll_event e = {.events = EPOLLIN, .data.u64 = 42};
    CHECK(ep >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e));
    CHECK(!epoll_wait(ep, &e, 1, 0));
    int other = dup(fd);
    CHECK(other >= 0 && !eventfd_write(other, 3) && !eventfd_write(fd, UINT64_MAX - 4));
    CHECK(eventfd_write(fd, 1) < 0 && errno == EAGAIN);
    CHECK(poll(&p, 1, 0) == 1 && p.revents == POLLIN);
    CHECK(epoll_wait(ep, &e, 1, 0) == 1 && e.data.u64 == 42);
    CHECK(read(fd, (void *)1, 8) < 0 && errno == EFAULT);
    struct iovec v[] = {{&n, 4}, {(char *)&n + 4, 4}};
    CHECK(readv(other, v, 2) == 8 && n == UINT64_MAX - 1);
    CHECK(!epoll_wait(ep, &e, 1, 0));
    e.events = EPOLLIN | EPOLLET;
    CHECK(!epoll_ctl(ep, EPOLL_CTL_MOD, fd, &e));
    CHECK(!eventfd_write(fd, 1) && epoll_wait(ep, &e, 1, 0) == 1);
    CHECK(!epoll_wait(ep, &e, 1, 0));
    CHECK(!eventfd_write(other, 2) && epoll_wait(ep, &e, 1, 0) == 1);
    CHECK(!eventfd_read(fd, &n) && n == 3);
    close(other);
    close(fd);
    close(ep);

    fd = eventfd(2, EFD_SEMAPHORE);
    CHECK(fd >= 0 && !eventfd_read(fd, &n) && n == 1);
    CHECK(!eventfd_read(fd, &n) && n == 1);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        usleep(20000);
        _exit(eventfd_write(fd, 1));
    }
    CHECK(!eventfd_read(fd, &n) && n == 1);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && !status);
    CHECK(!eventfd_write(fd, UINT64_MAX - 1));
    pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        usleep(20000);
        _exit(eventfd_read(fd, &n) || n != 1);
    }
    CHECK(!eventfd_write(fd, 1));
    CHECK(waitpid(pid, &status, 0) == pid && !status);
    close(fd);
    puts("eventfd ok");
    return 0;
}
