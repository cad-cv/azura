// Loopback backlog, concurrency and teardown. Compare exact kernel counts
// before and after each socket lifetime and fork stress boundary.
#include "inet.h"

static long pages, heap, slots;
static void check(void)
{
    assert(syscall(10000) == pages);
    assert(syscall(10003) == slots);
    assert(syscall(10005) == heap);
}
static struct sockaddr_in a;
static void cycles(void)
{
    int l = server(a, 64);
    for (int j = 0; j < 2000; j++) {
        int c = dial(a), p = accept(l, NULL, NULL);
        char b;
        assert(p >= 0 && write(c, "x", 1) == 1 && read(p, &b, 1) == 1 && b == 'x');
        close(c);
        close(p);
    }
    close(l);
}
static void clients(void)
{
    int l = server(a, 32);
    pid_t clients[32];
    for (int j = 0; j < 32; j++) {
        clients[j] = fork();
        assert(clients[j] >= 0);
        if (!clients[j]) {
            close(l);
            int c = dial(a), reply;
            assert(write(c, &j, 4) == 4 && read(c, &reply, 4) == 4 && reply == j);
            _exit(0);
        }
    }
    int peers[32];
    unsigned mask = 0;
    for (int j = 0; j < 32; j++) {
        int p = peers[j] = accept(l, NULL, NULL), n;
        assert(p >= 0 && read(p, &n, 4) == 4 && (unsigned)n < 32);
        mask |= 1u << n;
        assert(write(p, &n, 4) == 4);
    }
    assert(mask == ~0u);
    for (int j = 0; j < 32; j++) {
        reap(clients[j]);
        close(peers[j]);
    }
    close(l);
}
static void inherit(void)
{
    int l = server(a, 1), c = dial(a);
    for (unsigned n = 0; n < 500; n++) {
        pid_t child = fork();
        assert(child >= 0);
        if (!child)
            _exit(0);
        reap(child);
    }
    close(l);
    close(c);
}
int main(void)
{
    pages = syscall(10000);
    heap = syscall(10005);
    slots = syscall(10003);
    a = loop(18080);
    cycles();
    check();
    a = loop(18081);
    clients();
    check();
    a = loop(18082);
    inherit();
    check();
    puts("inetstress ok");
}
