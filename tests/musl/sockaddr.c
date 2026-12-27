// Abstract names include embedded zeroes. Check distinct lengths, release,
// automatic names and both connected and addressed datagram delivery.
#include "unix.h"

int main(void)
{
    struct sockaddr_un a = ABSTRACT, b = {0};
    int s = endpoint(SOCK_STREAM), c = endpoint(SOCK_STREAM);
    FAIL(bind(s, SA(a), 1), EINVAL);
    FAIL(bind(s, SA(a), 111), EINVAL);
    assert(!bind(s, SA(a), 6));
    FAIL(bind(c, SA(a), 6), EADDRINUSE);
    assert(!bind(c, SA(a), 5));
    struct stat st;
    FAIL(stat("a", &st), ENOENT);
    assert(!listen(s, 1));
    FAIL(connect(c, SA(a), 7), ECONNREFUSED);
    assert(!connect(c, SA(a), 6));
    socklen_t len = 4;
    int peer = accept(s, SA(b), &len);
    assert(peer >= 0 && len == 5 && !memcmp(&b, &a, 4));
    len = sizeof b;
    assert(!getpeername(c, SA(b), &len) && len == 6 && !memcmp(&a, &b, 6));
    close(s);
    s = endpoint(SOCK_STREAM);
    assert(!bind(s, SA(a), 6));
    close(s);
    close(peer);
    close(c);

    s = endpoint(SOCK_DGRAM | SOCK_NONBLOCK);
    c = endpoint(SOCK_DGRAM);
    assert(!bind(s, SA(a), 6));
    assert(!bind(c, SA(a), 2));
    len = sizeof b;
    assert(!getsockname(c, SA(b), &len) && len == 8 && !b.sun_path[0]);
    for (int i = 1; i <= 5; i++)
        assert(strchr("0123456789abcdef", b.sun_path[i]) && b.sun_path[i]);
    assert(sendto(c, "abc", 3, 0, SA(a), 6) == 3);
    struct sockaddr_un from;
    len = sizeof from;
    char data[8];
    assert(recvfrom(s, data, 8, 0, SA(from), &len) == 3);
    assert(len == 8 && !memcmp(&from, &b, 8) && !memcmp(data, "abc", 3));
    assert(sendto(s, "r", 1, 0, SA(from), len) == 1 && read(c, data, 8) == 1 && *data == 'r');
    assert(!connect(c, SA(a), 6));
    for (int i = 0; i < 10; i++)
        assert(send(c, "p", 1, MSG_DONTWAIT) == 1);
    FAIL(send(c, "p", 1, MSG_DONTWAIT), EAGAIN);
    assert(read(s, data, 8) == 1 && send(c, "p", 1, MSG_DONTWAIT) == 1);
    close(s);
    FAIL(send(c, "p", 1, 0), ECONNREFUSED);
    FAIL(send(c, "p", 1, 0), ENOTCONN);
    close(c);
    for (int kind = 1; kind <= 2; kind++) {
        int sv[2], on = 1;
        pair(kind, sv);
        assert(!setsockopt(sv[0], SOL_SOCKET, SO_PASSCRED, &on, sizeof on));
        assert(write(sv[0], "x", 1) == 1);
        len = sizeof b;
        assert(!getpeername(sv[1], SA(b), &len) && len == (kind == 1 ? 2 : 8));
        close(sv[0]);
        len = sizeof b;
        assert(!getpeername(sv[1], SA(b), &len) && len == (kind == 1 ? 2 : 8));
        close(sv[1]);
    }
    puts("sockaddr ok");
}
