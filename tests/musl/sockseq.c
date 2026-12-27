// AF_UNIX SOCK_SEQPACKET: connections with message boundaries.
// Every expectation also holds on Linux, where this program runs.
#include "unix.h"
#include <poll.h>

static int events(int fd)
{
    struct pollfd p = {fd, POLLIN | POLLOUT | POLLRDHUP, 0};
    assert(poll(&p, 1, 0) >= 0);
    return p.revents;
}

int main(void)
{
    alarm(25);
    signal(SIGPIPE, SIG_IGN);
    int sv[2], type;
    socklen_t len = sizeof type;
    char b[16];
    pair(SOCK_SEQPACKET, sv);
    assert(!getsockopt(sv[0], SOL_SOCKET, SO_TYPE, &type, &len) && type == SOCK_SEQPACKET);
    // Each send is one record, short reads discard the rest.
    assert(send(sv[0], "hello", 5, 0) == 5 && send(sv[0], "ab", 2, MSG_EOR) == 2);
    struct iovec v = {b, 3};
    struct msghdr h = {.msg_iov = &v, .msg_iovlen = 1};
    assert(recvmsg(sv[1], &h, 0) == 3 && h.msg_flags == MSG_TRUNC && !memcmp(b, "hel", 3));
    assert(recv(sv[1], b, sizeof b, MSG_PEEK) == 2);
    v.iov_len = sizeof b;
    assert(recvmsg(sv[1], &h, 0) == 2 && !h.msg_flags && !memcmp(b, "ab", 2));
    FAIL(recv(sv[1], b, 1, MSG_DONTWAIT), EAGAIN);
    assert(read(sv[1], b, 0) == 0 || errno == EAGAIN);
    // An address on a connected socket is ignored.
    struct sockaddr_un none = {AF_UNIX, "/nowhere"};
    assert(sendto(sv[1], "x", 1, 0, SA(none), sizeof none) == 1);
    assert(recv(sv[0], b, sizeof b, 0) == 1 && *b == 'x');
    // Queued records survive a close, then reads report end of file.
    assert(send(sv[0], "last", 4, 0) == 4 && !close(sv[0]));
    assert(events(sv[1]) & POLLHUP);
    assert(recv(sv[1], b, sizeof b, 0) == 4 && recv(sv[1], b, sizeof b, 0) == 0);
    FAIL(send(sv[1], "x", 1, 0), EPIPE);
    close(sv[1]);

    int l = endpoint(SOCK_SEQPACKET), c = endpoint(SOCK_SEQPACKET), other = endpoint(SOCK_STREAM);
    struct sockaddr_un addr = {AF_UNIX, "\0seqpacket"};
    FAIL(send(c, "x", 1, 0), ENOTCONN);
    FAIL(recv(c, b, 1, 0), ENOTCONN);
    assert(!bind(l, SA(addr), 12));
    FAIL(connect(c, SA(addr), 12), ECONNREFUSED);
    assert(!listen(l, 4));
    FAIL(connect(other, SA(addr), 12), ECONNREFUSED);
    pid_t pid = fork();
    if (!pid) {
        assert(!connect(c, SA(addr), 12));
        for (int i = 0; i < 1000; i++)
            assert(send(c, &i, 1 + i % 4, 0) == 1 + i % 4);
        _exit(0);
    }
    close(c);
    int a = accept4(l, NULL, NULL, SOCK_CLOEXEC);
    assert(a >= 0);
    for (int i = 0; i < 1000; i++)
        assert(recv(a, b, sizeof b, 0) == 1 + i % 4 && b[0] == (char)i);
    assert(!recv(a, b, sizeof b, 0));
    reap(pid);
    close(a);
    close(l);
    close(other);
    puts("sockseq ok");
}
