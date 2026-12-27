// Validate full backlog, descriptor exhaustion, exec inheritance and
// SYN timeout on a silent address in the isolated QEMU subnet.
#include "inet.h"

static void backlog(void)
{
    struct sockaddr_in a = loop(18100);
    int l = server(a, 1), first = dial(a);
    int extra = sock(SOCK_STREAM);
    if (connect(extra, SA(a), 16) < 0)
        assert(errno == ECONNRESET || errno == ECONNREFUSED);
    else {
        struct pollfd p = {extra, POLLIN, 0};
        assert(poll(&p, 1, 1000) == 1 && (p.revents & POLLERR));
        assert(option(extra, SOL_SOCKET, SO_ERROR) == ECONNRESET);
    }
    close(extra);
    int fd = accept(l, NULL, NULL);
    assert(fd >= 0);
    assert(!fcntl(l, F_SETFL, O_NONBLOCK));
    FAIL(accept(l, NULL, NULL), EAGAIN);
    close(fd);
    close(first);
    close(l);
}

static void options(void)
{
    int fd = sock(SOCK_DGRAM), v = 1;
    int opts[] = {SO_REUSEADDR, SO_REUSEPORT, SO_BROADCAST, SO_RCVBUF, SO_SNDBUF};
    for (int j = 0; j < 5; j++) {
        if (j >= 3)
            v = 8192;
        assert(!setsockopt(fd, SOL_SOCKET, opts[j], &v, 4));
        assert(option(fd, SOL_SOCKET, opts[j]) == (j >= 3 ? 16384 : 1));
    }
    v = 32;
    assert(!setsockopt(fd, IPPROTO_IP, IP_TTL, &v, 4) && option(fd, IPPROTO_IP, IP_TTL) == 32);
    close(fd);
}
int main(int argc, char **argv)
{
    (void)argv;
    if (argc == 1) {
        assert(option(1023, SOL_SOCKET, SO_TYPE) == SOCK_STREAM);
        FAIL(fcntl(1022, F_GETFD), EBADF);
        assert(write(1023, "inherited", 9) == 9);
        return 0;
    }
    options();
    backlog();
    struct sockaddr_in a = loop(18101);
    int l = server(a, 4), c = dial(a), p = accept(l, NULL, NULL);
    assert(dup2(c, 1023) == 1023 && dup3(c, 1022, O_CLOEXEC) == 1022);
    close(c);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        execl("/bin/inetlimits", "exec", NULL);
        _exit(127);
    }
    reap(child);
    char b[9];
    assert(read(p, b, 9) == 9 && !memcmp(b, "inherited", 9));
    close(p);
    close(l);
    close(1023);
    close(1022);
    for (int j = 3; j < 1024; j++)
        assert(sock(SOCK_STREAM) == j);
    FAIL(socket(AF_INET, SOCK_STREAM, 0), EMFILE);
    for (int j = 3; j < 1024; j++)
        close(j);
    a = host(18202);
    a.sin_addr.s_addr = inet_addr("10.0.2.250");
    c = sock(SOCK_STREAM);
    FAIL(connect(c, SA(a), 16), ETIMEDOUT);
    close(c);
    puts("inetlimits ok");
}
