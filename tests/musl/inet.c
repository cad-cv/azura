// QEMU gateway UDP, TCP, forced reset, refused connect and host forwarding.
// Also verify the live descriptor link and port allocation.
#include "inet.h"

static void udp(void)
{
    int fd = sock(SOCK_DGRAM);
    struct sockaddr_in a = host(19080), peer = {0};
    char buf[1473], reply[1473];
    for (unsigned i = 0; i < sizeof buf; i++)
        buf[i] = i;
    FAIL(sendto(fd, buf, 1473, 0, SA(a), 16), EMSGSIZE);
    assert(sendto(fd, buf, 1472, 0, SA(a), 16) == 1472);
    socklen_t len = 16;
    assert(recvfrom(fd, reply, sizeof reply, MSG_PEEK, SA(peer), &len) == 1472);
    assert(!memcmp(buf, reply, 1472) && !memcmp(&a, &peer, 16));
    assert(recv(fd, reply, 1, MSG_TRUNC) == 1472);
    assert(!connect(fd, SA(a), 16));
    assert(!getpeername(fd, SA(peer), &len) && !memcmp(&peer, &a, 16));
    assert(write(fd, "ab", 2) == 2 && write(fd, "c", 1) == 1);
    assert(read(fd, reply, 10) == 2 && !memcmp(reply, "ab", 2));
    assert(read(fd, reply, 10) == 1 && *reply == 'c');
    FAIL(recv(fd, buf, 1, MSG_DONTWAIT), EAGAIN);
    assert(!getsockname(fd, SA(peer), &len));
    assert(peer.sin_addr.s_addr == inet_addr("10.0.2.15"));
    assert(ntohs(peer.sin_port) >= 32768 && ntohs(peer.sin_port) <= 60999);
    close(fd);
}
static void tcp(void)
{
    int fd = dial(host(19080)), one = 1;
    assert(!setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, 4) &&
           option(fd, SOL_SOCKET, SO_KEEPALIVE));
    assert(!setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, 4) &&
           option(fd, IPPROTO_TCP, TCP_NODELAY));
    for (int opt = TCP_KEEPIDLE; opt <= TCP_KEEPCNT; opt++) {
        int delay = 12;
        assert(!setsockopt(fd, IPPROTO_TCP, opt, &delay, 4));
        assert(option(fd, IPPROTO_TCP, opt) == delay);
        delay = 0;
        FAIL(setsockopt(fd, IPPROTO_TCP, opt, &delay, 4), EINVAL);
    }
    struct sockaddr_in local, remote, target = host(19080);
    socklen_t len = 16;
    assert(!getpeername(fd, SA(remote), &len) && !memcmp(&remote, &target, 16));
    assert(!getsockname(fd, SA(local), &len));
    assert(ntohs(local.sin_port) >= 32768 && ntohs(local.sin_port) <= 60999);
    char buf[128], path[48];
    sprintf(path, "/proc/self/fd/%d", fd);
    assert(readlink(path, buf, sizeof buf) > 8 && !memcmp(buf, "socket:[", 8));
    assert(write(fd, "hello", 5) == 5 && !shutdown(fd, SHUT_WR));
    assert(recv(fd, buf, 5, MSG_WAITALL) == 5 && !memcmp(buf, "hello", 5));
    assert(read(fd, buf, 1) == 0);
    FAIL(send(fd, "x", 1, MSG_NOSIGNAL), EPIPE);
    close(fd);
    fd = dial(host(19082));
    assert(write(fd, "mid-transfer", 12) == 12);
    int r = read(fd, buf, 1);
    assert(!r || (r < 0 && errno == ECONNRESET));
    close(fd);
    fd = sock(SOCK_STREAM);
    struct sockaddr_in a = loop(18001);
    FAIL(connect(fd, SA(a), 16), ECONNREFUSED);
    close(fd);
}
int main(void)
{
    FAIL(socket(AF_INET6, SOCK_DGRAM, 0), EAFNOSUPPORT);
    FAIL(socket(AF_INET, SOCK_RAW, IPPROTO_TCP), EPROTONOSUPPORT);
    udp();
    tcp();
    struct sockaddr_in a = host(8080);
    a.sin_addr.s_addr = 0;
    int l = server(a, 4);
    puts("forward ready");
    fflush(stdout);
    int c = accept(l, NULL, NULL);
    char b[8];
    assert(c >= 0 && recv(c, b, 7, MSG_WAITALL) == 7 && !memcmp(b, "forward", 7));
    assert(write(c, b, 7) == 7 && getchar() == 'y');
    close(c);
    close(l);
    puts("inet ok");
}
