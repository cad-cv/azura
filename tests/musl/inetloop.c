// Loopback bulk data: lent payloads, odd sizes, small writes without Nagle,
// peeks, many unread connections and payload that outlives its sender.
#include "inet.h"

static unsigned char out[300000], in[300000];

static void connection(int *f)
{
    struct sockaddr_in a = loop(0);
    socklen_t n = sizeof a;
    int l = server(a, 1), one = 1;
    assert(!getsockname(l, SA(a), &n));
    f[0] = dial(a);
    f[1] = accept(l, 0, 0);
    assert(f[1] >= 0 && !setsockopt(f[0], IPPROTO_TCP, TCP_NODELAY, &one, sizeof one));
    close(l);
}
static size_t fill(int fd)
{
    size_t sent = 0;
    ssize_t r;
    while ((r = send(fd, out + sent % 251, 65536, MSG_DONTWAIT)) > 0)
        sent += r;
    assert(r == -1 && errno == EAGAIN);
    return sent;
}
static void drain(int fd, size_t size)
{
    for (size_t done = 0; done < size;) {
        ssize_t r = read(fd, in, 290000);
        assert(r > 0 && !memcmp(in, out + done % 251, r));
        done += r;
    }
}
int main(void)
{
    int f[2], many[24][2];
    size_t held[24];
    for (unsigned i = 0; i < sizeof out; i++)
        out[i] = i % 251;
    connection(f);
    // Echoless stream of odd sizes, read in other odd sizes.
    pid_t pid = fork();
    if (!pid) {
        for (int k = 0; k < 40; k++)
            for (size_t done = 0, n; done < 251 * 1000; done += n) {
                n = 251 * 1000 - done < 7777u * (k + 1) ? 251 * 1000 - done : 7777u * (k + 1);
                full(f[0], out + done, n, 1);
            }
        _exit(0);
    }
    for (size_t done = 0; done < 40u * 251 * 1000;) {
        size_t want = 40u * 251 * 1000 - done;
        ssize_t r = recv(f[1], in, want < 33333 ? want : 33333, done % 3 ? 0 : MSG_PEEK);
        assert(r > 0 && !memcmp(in, out + done % 251, r));
        if (done % 3)
            done += r;
        else {
            assert(read(f[1], in, 1) == 1 && in[0] == done % 251);
            done++;
        }
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid && !status);
    // One segment made of many tiny pieces.
    for (int i = 0; i < 3000; i++)
        assert(write(f[0], out + i, 1) == 1);
    full(f[1], in, 3000, 0);
    assert(!memcmp(in, out, 3000));
    // The payload stays readable after its sender has closed.
    full(f[0], out, 100000, 1);
    close(f[0]);
    full(f[1], in, 100000, 0);
    assert(!memcmp(in, out, 100000) && read(f[1], in, 1) == 0);
    close(f[1]);
    // More unread data than may be lent. The other connections keep working.
    for (int i = 0; i < 24; i++) {
        connection(many[i]);
        held[i] = fill(many[i][0]);
        assert(held[i] >= 65536);
    }
    for (int i = 23; i >= 0; i--) {
        struct pollfd p = {many[i][0], POLLOUT, 0};
        drain(many[i][1], held[i]);
        assert(poll(&p, 1, 2000) == 1 && p.revents == POLLOUT);
        close(many[i][0]);
        close(many[i][1]);
    }
    puts("inetloop ok");
}
