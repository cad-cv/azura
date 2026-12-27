// Resource invariants at both stress boundaries. Guest counters report
// free frames, occupied task slots and live kernel heap bytes.
#include "unix.h"

static long pages, slots, heap;
static void snapshot(void)
{
    pages = syscall(10000);
    slots = syscall(10003);
    heap = syscall(10005);
    assert(pages > 0 && slots == 1 && heap > 0);
}
static void check(void)
{
    assert(syscall(10000) == pages);
    assert(syscall(10003) == slots);
    assert(syscall(10005) == heap);
}

int main(void)
{
    struct sockaddr_un a = ABSTRACT;
    snapshot();
    int l = endpoint(SOCK_STREAM);
    assert(!bind(l, SA(a), 6) && !listen(l, 4));
    for (int i = 0; i < 5000; i++) {
        int c = endpoint(SOCK_STREAM);
        assert(!connect(c, SA(a), 6));
        assert(write(c, "x", 1) == 1);
        int p = accept(l, NULL, NULL);
        char b;
        assert(p >= 0 && read(p, &b, 1) == 1 && b == 'x');
        close(p);
        close(c);
    }
    close(l);
    check();
    snapshot();
    for (int i = 0; i < 1000; i++) {
        int sv[2];
        pair(SOCK_STREAM, sv);
        pid_t child = fork();
        assert(child >= 0);
        if (!child) {
            int fd = endpoint(SOCK_STREAM);
            assert(!bind(fd, SA(a), 6) && !listen(fd, 1));
            int c = endpoint(SOCK_STREAM);
            assert(!connect(c, SA(a), 6));
            assert(write(c, "pending", 7) == 7 && write(sv[0], "x", 1) == 1);
            _exit(0);
        }
        close(sv[0]);
        reap(child);
        char b;
        assert(read(sv[1], &b, 1) == 1 && b == 'x');
        assert(read(sv[1], &b, 1) == 0);
        close(sv[1]);
        check();
    }
    puts("sockstress ok");
}
