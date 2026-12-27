// Send files, pipes and sockets through SCM_RIGHTS. Check truncation,
// the 253-fd boundary, peek ownership and collection of queued cycles.
#include "unix.h"
#include <sys/resource.h>
#include <sys/file.h>

union control {
    struct cmsghdr align;
    char bytes[CMSG_SPACE(254 * sizeof(int))];
};

static int sendfds(int s, int *fds, int n)
{
    union control u = {0};
    struct iovec v[] = {{"a", 1}, {"bc", 2}};
    struct msghdr h = {.msg_iov = v,
                       .msg_iovlen = 2,
                       .msg_control = u.bytes,
                       .msg_controllen = CMSG_SPACE(n * sizeof(int))};
    struct cmsghdr *c = CMSG_FIRSTHDR(&h);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(n * sizeof(int));
    memcpy(CMSG_DATA(c), fds, n * sizeof(int));
    return sendmsg(s, &h, 0);
}

static int receive(int s, int *fds, int cap, int flags, int trunc)
{
    union control u = {0};
    char b[3];
    struct iovec v[] = {{b, 2}, {b + 2, 1}};
    struct msghdr h = {.msg_iov = v,
                       .msg_iovlen = 2,
                       .msg_control = u.bytes,
                       .msg_controllen = CMSG_LEN(cap * sizeof(int))};
    assert(recvmsg(s, &h, flags) == 3 && !memcmp(b, "abc", 3));
    assert(!!(h.msg_flags & MSG_CTRUNC) == trunc);
    struct cmsghdr *c = CMSG_FIRSTHDR(&h);
    assert(c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS);
    int count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
    assert(count <= cap && count > 0);
    memcpy(fds, CMSG_DATA(c), count * sizeof(int));
    for (int i = 0; i < count; i++)
        assert(fcntl(fds[i], F_GETFD) == !!(flags & MSG_CMSG_CLOEXEC));
    return count;
}

static void exchange(int type)
{
    int s[2], p[2], sock[2], fds[254];
    pair(type, s);
    pair(SOCK_STREAM, sock);
    assert(!pipe(p));
    int fd = open("/tmp/send", O_CREAT | O_RDWR, 0600);
    assert(fd >= 0 && !unlink("/tmp/send"));
    assert(write(fd, "file", 4) == 4 && !lseek(fd, 0, SEEK_SET));
    assert(sendfds(s[0], (int[]){fd, p[1], sock[0]}, 3) == 3);
    close(fd);
    close(p[1]);
    close(sock[0]);
    assert(receive(s[1], fds, 3, MSG_PEEK, 0) == 3);
    for (int i = 0; i < 3; i++)
        close(fds[i]);
    assert(receive(s[1], fds, 3, MSG_CMSG_CLOEXEC, 0) == 3);
    char b[4];
    assert(read(fds[0], b, 4) == 4 && !memcmp(b, "file", 4));
    assert(write(fds[1], "p", 1) == 1 && read(p[0], b, 1) == 1 && *b == 'p');
    assert(write(fds[2], "s", 1) == 1 && read(sock[1], b, 1) == 1 && *b == 's');
    for (int i = 0; i < 3; i++)
        close(fds[i]);
    assert(!read(p[0], b, 1) && !read(sock[1], b, 1));
    close(p[0]);
    close(sock[1]);

    for (int i = 0; i < 254; i++)
        fds[i] = s[0];
    FAIL(sendfds(s[0], fds, 254), EINVAL);
    FAIL(sendfds(s[0], (int[]){s[1], -1}, 2), EBADF);
    assert(sendfds(s[0], fds, 253) == 3);
    assert(sendfds(s[0], fds, 3) == 3);
    // A failed copyout must leave the original small table and message intact.
    char data[3];
    struct iovec v = {data, sizeof data};
    struct msghdr bad = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = (void *)1,
                         .msg_controllen = CMSG_LEN(253 * sizeof(int))};
    long heap = syscall(10005);
    FAIL(recvmsg(s[1], &bad, 0), EFAULT);
    assert(syscall(10005) == heap);
    assert(receive(s[1], fds, 253, 0, 0) == 253);
    for (int i = 0; i < 253; i++)
        close(fds[i]);
    assert(receive(s[1], fds, 3, 0, 0) == 3);
    for (int i = 0; i < 3; i++)
        close(fds[i]);
    assert(!setrlimit(RLIMIT_NOFILE, &(struct rlimit){64,1024}));
    for (int i = 0; i < 253; i++) fds[i] = s[0];
    assert(sendfds(s[0], fds, 253) == 3);
    assert(sendfds(s[0], fds, 3) == 3);
    int count = receive(s[1], fds, 253, 0, 1);
    assert(count == 59);
    assert(!setrlimit(RLIMIT_NOFILE, &(struct rlimit){1024,1024}));
    for (int i = 0; i < count; i++)
        close(fds[i]);
    assert(receive(s[1], fds, 1, 0, 1) == 1);
    close(fds[0]);
    assert(!pipe(p));
    assert(sendfds(s[0], (int[]){s[1], p[1], s[0]}, 3) == 3);
    close(p[1]);
    close(s[1]);
    close(s[0]);
    assert(!read(p[0], b, 1));
    close(p[0]);
}

int main(void)
{
    // The only remaining reference to the child's writer is in flight.
    int carrier[2], pipefd[2];
    pair(SOCK_STREAM, carrier);
    assert(!pipe(pipefd));
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        assert(sendfds(carrier[0], pipefd + 1, 1) == 3);
        _exit(0);
    }
    close(carrier[0]);
    close(pipefd[1]);
    reap(child);
    int writer;
    assert(receive(carrier[1], &writer, 1, 0, 0) == 1);
    close(carrier[1]);
    assert(write(writer, "y", 1) == 1);
    close(writer);
    char c;
    assert(read(pipefd[0], &c, 1) == 1 && c == 'y' && read(pipefd[0], &c, 1) == 0);
    close(pipefd[0]);

    // Closing unread rights also releases description-owned flock locks.
    pair(SOCK_STREAM, carrier);
    int held = open("/tmp/locked", O_RDWR | O_CREAT, 0600);
    int other = open("/tmp/locked", O_RDWR);
    assert(held >= 0 && other >= 0 && !unlink("/tmp/locked"));
    assert(!flock(held, LOCK_EX) && sendfds(carrier[0], &held, 1) == 3);
    close(held);
    FAIL(flock(other, LOCK_EX | LOCK_NB), EWOULDBLOCK);
    close(carrier[1]);
    assert(!flock(other, LOCK_EX | LOCK_NB));
    close(other);
    close(carrier[0]);

    exchange(SOCK_STREAM);
    exchange(SOCK_DGRAM);
    int a[2], b[2];
    pair(SOCK_STREAM, a);
    pair(SOCK_DGRAM, b);
    assert(sendfds(a[0], b + 1, 1) == 3 && sendfds(b[0], a + 1, 1) == 3);
    close(a[1]);
    close(b[1]);
    close(a[0]);
    close(b[0]);
    puts("sockrights ok");
}
