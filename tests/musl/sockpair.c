// Socketpair streams and datagrams. bulk checks a full MiB across fork,
// while main checks boundaries, truncation, half-close and SIGPIPE.
#include "unix.h"

static volatile sig_atomic_t pipes;
static void caught(int sig)
{
    pipes += sig == SIGPIPE;
}

static void bulk(int type)
{
    int sv[2];
    pair(type, sv);
    unsigned char b[8192];
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        close(sv[0]);
        unsigned sum = 0;
        for (unsigned pos = 0; pos < 1048576;) {
            ssize_t n = read(sv[1], b, sizeof b);
            assert(n > 0 && (type == SOCK_STREAM || n == sizeof b));
            for (int i = 0; i < n; i++, pos++) {
                assert(b[i] == (unsigned char)(pos + (pos >> 13)));
                sum += b[i];
            }
        }
        assert(write(sv[1], &sum, sizeof sum) == sizeof sum);
        _exit(0);
    }
    close(sv[1]);
    unsigned sum = 0, reply;
    for (unsigned pos = 0; pos < 1048576; pos += sizeof b) {
        for (unsigned i = 0; i < sizeof b; i++) {
            b[i] = i + (pos >> 13);
            sum += b[i];
        }
        for (size_t i = 0; i < sizeof b;) {
            ssize_t n = write(sv[0], b + i, sizeof b - i);
            assert(n > 0);
            i += n;
        }
    }
    assert(read(sv[0], &reply, sizeof reply) == sizeof reply && sum == reply);
    reap(child);
    close(sv[0]);
}

int main(void)
{
    int s[2];
    char b[16];
    FAIL(socket(AF_INET, SOCK_STREAM, 0), EAFNOSUPPORT);
    FAIL(socket(AF_UNIX, SOCK_RDM, 0), ESOCKTNOSUPPORT);
    for (int i = 1; i <= 2; i++) {
        bulk(i);
        pair(i, s);
        struct iovec out[] = {{"ab", 2}, {"cde", 3}}, in[] = {{b, 3}, {b + 3, 2}};
        assert(writev(s[0], out, 2) == 5 && write(s[0], "fg", 2) == 2);
        assert(recv(s[1], b, 1, MSG_PEEK) == 1 && *b == 'a');
        int bytes;
        assert(!ioctl(s[1], FIONREAD, &bytes) && bytes == (i == 1 ? 7 : 5));
        assert(readv(s[1], in, 2) == 5 && !memcmp(b, "abcde", 5));
        assert(read(s[1], b, sizeof b) == 2 && !memcmp(b, "fg", 2));
        assert(send(s[1], b, 2, 0) == 2 && read(s[0], b, 2) == 2);
        assert(!memcmp(b, "fg", 2));
        close(s[0]);
        close(s[1]);
    }
    pair(SOCK_DGRAM, s);
    assert(send(s[0], "packet", 6, 0) == 6);
    assert(recv(s[1], b, 2, MSG_TRUNC | MSG_PEEK) == 6);
    struct iovec v = {b, 2};
    struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1};
    assert(recvmsg(s[1], &m, 0) == 2 && m.msg_flags & MSG_TRUNC);
    assert(send(s[1], b, 0, 0) == 0 && recv(s[0], b, 2, 0) == 0);
    close(s[1]);
    FAIL(send(s[0], b, 1, 0), ECONNREFUSED);
    close(s[0]);

    signal(SIGPIPE, caught);
    int lone = endpoint(SOCK_STREAM);
    FAIL(write(lone, "x", 1), ENOTCONN);
    assert(!pipes);
    close(lone);
    pair(SOCK_STREAM, s);
    assert(!shutdown(s[1], SHUT_RDWR));
    assert(!read(s[0], b, 1));
    FAIL(send(s[0], b, 1, MSG_NOSIGNAL), EPIPE);
    close(s[0]);
    close(s[1]);
    pair(SOCK_STREAM, s);
    assert(write(s[0], "xy", 2) == 2 && !shutdown(s[0], SHUT_WR));
    assert(recv(s[1], b, 10, MSG_WAITALL) == 2 && read(s[1], b, 10) == 0);
    assert(write(s[1], b, 1) == 1 && read(s[0], b, 1) == 1);
    FAIL(send(s[0], b, 1, MSG_NOSIGNAL), EPIPE);
    assert(!pipes);
    FAIL(write(s[0], "x", 1), EPIPE);
    assert(pipes == 1);
    assert(!shutdown(s[0], SHUT_RD));
    FAIL(send(s[1], b, 1, MSG_NOSIGNAL), EPIPE);
    close(s[0]);
    FAIL(write(s[1], b, 1), EPIPE);
    assert(pipes == 2);
    close(s[1]);
    pair(SOCK_STREAM, s);
    assert(write(s[0], "unread", 6) == 6);
    close(s[1]);
    FAIL(read(s[0], b, 1), ECONNRESET);
    assert(!read(s[0], b, 1));
    close(s[0]);
    puts("sockpair ok");
}
