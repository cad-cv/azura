// Edge-triggered, one-shot and exclusive epoll on pipes, sockets, eventfd
// and ptys. Every expectation also holds on Linux, where this program runs.
#include "unix.h"
#include "uring.h"
#include <poll.h>
#include <pty.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <termios.h>
#include <stdbool.h>

static int ep;

static void ctl(int op, int fd, uint32_t events)
{
    struct epoll_event e = {.events = events, .data.fd = fd};
    assert(!epoll_ctl(ep, op, fd, &e));
}

// Events reported right now for one watched descriptor, zero if none.
static uint32_t now(int fd)
{
    struct epoll_event e[4];
    int n = epoll_wait(ep, e, 4, 0);
    assert(n >= 0 && n <= 1);
    if (n)
        assert(e[0].data.fd == fd);
    return n ? e[0].events : 0;
}

static void pipes(void)
{
    int p[2];
    static char buf[65536];
    ep = epoll_create1(EPOLL_CLOEXEC);
    assert(ep >= 0 && !pipe2(p, O_NONBLOCK));
    ctl(EPOLL_CTL_ADD, p[0], EPOLLIN | EPOLLET);
    assert(!now(p[0]));
    assert(write(p[1], "ab", 2) == 2);
    assert(now(p[0]) == EPOLLIN && !now(p[0]));
    // A partial read is no new edge, another write is.
    assert(read(p[0], buf, 1) == 1 && !now(p[0]));
    assert(write(p[1], "c", 1) == 1 && now(p[0]) == EPOLLIN && !now(p[0]));
    // Data that was consumed before the wait is not reported.
    assert(write(p[1], "d", 1) == 1 && read(p[0], buf, 9) == 3 && !now(p[0]));
    // MOD rearms a condition that still holds.
    assert(write(p[1], "e", 1) == 1 && now(p[0]) == EPOLLIN);
    ctl(EPOLL_CTL_MOD, p[0], EPOLLIN | EPOLLET);
    assert(now(p[0]) == EPOLLIN && !now(p[0]));
    // Hangup is an edge of its own and needs no interest bit.
    assert(!close(p[1]));
    assert(now(p[0]) == (EPOLLIN | EPOLLHUP) && !now(p[0]));
    assert(!close(p[0]));

    assert(!pipe2(p, O_NONBLOCK));
    ctl(EPOLL_CTL_ADD, p[1], EPOLLOUT | EPOLLET);
    assert(now(p[1]) == EPOLLOUT && !now(p[1]));
    memset(buf, 'x', sizeof buf);
    assert(write(p[1], buf, sizeof buf) == sizeof buf && !now(p[1]));
    FAIL(write(p[1], buf, 1), EAGAIN);
    assert(read(p[0], buf, 4096) == 4096);
    assert(now(p[1]) == EPOLLOUT && !now(p[1]));
    // Room that was already reported is no edge.
    assert(read(p[0], buf, 4096) == 4096 && !now(p[1]));
    assert(!close(p[0]) && (now(p[1]) & EPOLLERR) && !now(p[1]));
    assert(!close(p[1]) && !close(ep));
}

static void sockets(int type)
{
    int sv[2];
    char c[8];
    ep = epoll_create1(0);
    assert(!socketpair(AF_UNIX, type | SOCK_NONBLOCK, 0, sv));
    ctl(EPOLL_CTL_ADD, sv[0], EPOLLIN | EPOLLRDHUP | EPOLLET);
    assert(!now(sv[0]));
    assert(send(sv[1], "a", 1, 0) == 1 && now(sv[0]) == EPOLLIN && !now(sv[0]));
    assert(send(sv[1], "b", 1, 0) == 1 && now(sv[0]) == EPOLLIN);
    assert(recv(sv[0], c, 1, 0) == 1 && !now(sv[0]));
    assert(recv(sv[0], c, 1, 0) == 1 && !now(sv[0]));
    FAIL(recv(sv[0], c, 1, 0), EAGAIN);
    // Both directions: consumption by the peer reports writability.
    ctl(EPOLL_CTL_MOD, sv[0], EPOLLIN | EPOLLOUT | EPOLLET);
    assert(now(sv[0]) == EPOLLOUT && !now(sv[0]));
    char block[4096] = {0};
    while (send(sv[0], block, sizeof block, 0) > 0) {}
    assert(errno == EAGAIN);
    now(sv[0]);
    assert(!now(sv[0]));
    while (recv(sv[1], block, sizeof block, 0) > 0) {}
    assert(now(sv[0]) == EPOLLOUT && !now(sv[0]));
    if (type != SOCK_DGRAM) {
        ctl(EPOLL_CTL_MOD, sv[0], EPOLLIN | EPOLLRDHUP | EPOLLET);
        assert(!now(sv[0]) && !shutdown(sv[1], SHUT_WR));
        assert(now(sv[0]) == (EPOLLIN | EPOLLRDHUP) && !now(sv[0]));
        close(sv[1]);
        assert(now(sv[0]) == (EPOLLIN | EPOLLRDHUP | EPOLLHUP) && !now(sv[0]));
    } else
        close(sv[1]);
    close(sv[0]);
    close(ep);
}

static void counters(void)
{
    eventfd_t n;
    int fd = eventfd(0, EFD_NONBLOCK);
    ep = epoll_create1(0);
    ctl(EPOLL_CTL_ADD, fd, EPOLLIN | EPOLLOUT | EPOLLET);
    assert(now(fd) == EPOLLOUT && !now(fd));
    // Delivery reports the whole state, not only the edge that caused it.
    assert(!eventfd_write(fd, 1) && now(fd) == (EPOLLIN | EPOLLOUT) && !now(fd));
    assert(!eventfd_write(fd, 1) && now(fd) == (EPOLLIN | EPOLLOUT) && !now(fd));
    assert(!eventfd_read(fd, &n) && n == 2 && now(fd) == EPOLLOUT && !now(fd));

    // One-shot watches stay silent until modified, even level-triggered.
    ctl(EPOLL_CTL_MOD, fd, EPOLLIN | EPOLLONESHOT);
    assert(!now(fd) && !eventfd_write(fd, 1) && now(fd) == EPOLLIN && !now(fd));
    assert(!eventfd_write(fd, 1) && !now(fd));
    ctl(EPOLL_CTL_MOD, fd, EPOLLIN | EPOLLONESHOT | EPOLLET);
    assert(now(fd) == EPOLLIN && !now(fd) && !eventfd_write(fd, 1) && !now(fd));

    // Two edge watches of one description fire independently.
    int other = dup(fd);
    ctl(EPOLL_CTL_MOD, fd, EPOLLIN | EPOLLET);
    ctl(EPOLL_CTL_ADD, other, EPOLLIN | EPOLLET);
    struct epoll_event e[4];
    assert(epoll_wait(ep, e, 4, 0) == 2 && !epoll_wait(ep, e, 4, 0));
    assert(!eventfd_write(fd, 1));
    assert(epoll_wait(ep, e, 1, 0) == 1 && epoll_wait(ep, e + 1, 1, 0) == 1);
    assert(e[0].data.fd != e[1].data.fd && !epoll_wait(ep, e, 4, 0));
    close(other);
    close(fd);
    close(ep);
}

// Idle registrations take their place when signalled. Rotate past the
// returned batch, including when a MOD changes the data of a queued watch.
static void rotation(void)
{
    int fd[3];
    struct epoll_event e[3], mod = {.events = EPOLLIN, .data.u64 = 0x9876543210ULL};
    ep = epoll_create1(0);
    for (int i = 0; i < 3; i++) {
        fd[i] = eventfd(0, EFD_NONBLOCK);
        ctl(EPOLL_CTL_ADD, fd[i], EPOLLIN);
    }
    ctl(EPOLL_CTL_MOD, fd[0], EPOLLIN);
    for (int i = 2; i >= 0; i--)
        assert(!eventfd_write(fd[i], 1));
    assert(epoll_wait(ep, e, 2, -1) == 2 && e[0].data.fd == fd[2] && e[1].data.fd == fd[1]);
    assert(!epoll_ctl(ep, EPOLL_CTL_MOD, fd[2], &mod));
    assert(epoll_wait(ep, e, 2, 10) == 2 && e[0].data.fd == fd[0] && e[1].data.u64 == mod.data.u64);
    eventfd_t n;
    assert(!eventfd_read(fd[1], &n) && n == 1);
    assert(epoll_wait(ep, e, 3, 0) == 2 && e[0].data.fd == fd[0] && e[1].data.u64 == mod.data.u64);
    for (int i = 0; i < 3; i++)
        close(fd[i]);
    assert(!epoll_wait(ep, e, 3, 0));
    close(ep);
}

// A failed MOD or result copy must not consume a one-shot registration.
static void faults(void)
{
    size_t page = sysconf(_SC_PAGESIZE);
    char *p = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(p != MAP_FAILED && !mprotect(p + page, page, PROT_NONE));
    struct epoll_event *last = (void *)(p + page - sizeof *last);
    struct epoll_event *split = (void *)(p + page - 8);
    int a = eventfd(1, 0), b = eventfd(1, 0);
    ep = epoll_create1(0);
    ctl(EPOLL_CTL_ADD, a, EPOLLIN | EPOLLONESHOT);
    ctl(EPOLL_CTL_ADD, b, EPOLLIN | EPOLLONESHOT);
    FAIL(epoll_ctl(ep, EPOLL_CTL_MOD, a, split), EFAULT);
    FAIL(write(b, p + page - 4, 8), EFAULT);
    FAIL(epoll_wait(ep, last + 1, 1, 0), EFAULT);
    assert(epoll_wait(ep, last, 2, 0) == 1 && last->data.fd == a);
    assert(epoll_wait(ep, last, 1, 0) == 1 && last->data.fd == b);
    assert(!epoll_wait(ep, last, 1, 0));
    FAIL(read(a, p + page - 4, 8), EFAULT);
    assert(!mprotect(p + page, page, PROT_READ | PROT_WRITE));
    *split = (struct epoll_event){.events = EPOLLIN | EPOLLET, .data.fd = b};
    assert(!epoll_ctl(ep, EPOLL_CTL_MOD, b, split));
    assert(epoll_wait(ep, split, 1, 0) == 1 && split->data.fd == b && !now(b));
    eventfd_t n;
    assert(!eventfd_read(b, &n) && n == 1);
    assert(!munmap(p, 2 * page));
    close(a);
    close(b);
    close(ep);
}

// A write and then a MOD must each wake a ring polling the set.
static void ring_poll(void)
{
    struct ring r;
    int fd = eventfd(0, EFD_NONBLOCK);
    ep = epoll_create1(0);
    assert(!ring_open(&r, 4, 0, 0));
    ctl(EPOLL_CTL_ADD, fd, EPOLLIN | EPOLLONESHOT);
    for (int i = 0; i < 2; i++) {
        push(&r, (struct sqe){.op = 6, .fd = ep, .opflags = POLLIN});
        assert(enter(&r, 1, 0) == 1 && !ready(&r));
        if (i)
            ctl(EPOLL_CTL_MOD, fd, EPOLLIN | EPOLLONESHOT);
        else
            assert(!eventfd_write(fd, 1));
        assert(!enter(&r, 0, 1) && pop(&r).res == POLLIN && !ready(&r));
        assert(now(fd) == EPOLLIN && !now(fd));
    }
    ring_close(&r);
    close(fd);
    close(ep);
}

static void terminals(void)
{
    int m, s;
    struct termios raw;
    char c[64];
    assert(!openpty(&m, &s, NULL, NULL, NULL));
    assert(!tcgetattr(s, &raw));
    cfmakeraw(&raw);
    assert(!tcsetattr(s, TCSANOW, &raw));
    ep = epoll_create1(0);
    ctl(EPOLL_CTL_ADD, s, EPOLLIN | EPOLLET);
    assert(!now(s) && write(m, "a", 1) == 1);
    assert(epoll_wait(ep, &(struct epoll_event){0}, 1, 1000) == 1 && !now(s));
    assert(write(m, "b", 1) == 1);
    assert(epoll_wait(ep, &(struct epoll_event){0}, 1, 1000) == 1 && !now(s));
    assert(read(s, c, sizeof c) == 2 && !now(s));
    assert(!epoll_ctl(ep, EPOLL_CTL_DEL, s, NULL));
    ctl(EPOLL_CTL_ADD, m, EPOLLIN | EPOLLET);
    assert(!now(m) && write(s, "xy", 2) == 2);
    assert(epoll_wait(ep, &(struct epoll_event){0}, 1, 1000) == 1 && !now(m));
    assert(read(m, c, 1) == 1 && !now(m));
    close(s);
    struct epoll_event e;
    assert(epoll_wait(ep, &e, 1, 1000) == 1 && (e.events & EPOLLHUP));
    close(m);
    close(ep);
}

static void exclusive(void)
{
    int fd = eventfd(0, EFD_NONBLOCK), self = epoll_create1(0);
    ep = epoll_create1(0);
    struct epoll_event e = {.events = EPOLLIN | EPOLLEXCLUSIVE | EPOLLONESHOT};
    FAIL(epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e), EINVAL);
    e.events = EPOLLIN | EPOLLRDHUP | EPOLLEXCLUSIVE;
    FAIL(epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e), EINVAL);
    e.events = EPOLLIN | EPOLLEXCLUSIVE;
    FAIL(epoll_ctl(ep, EPOLL_CTL_ADD, self, &e), EINVAL);
    assert(!epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e));
    FAIL(epoll_ctl(ep, EPOLL_CTL_MOD, fd, &e), EINVAL);
    e.events = EPOLLIN;
    FAIL(epoll_ctl(ep, EPOLL_CTL_MOD, fd, &e), EINVAL);
    close(ep);

    // Four sleeping processes, one event: at least one wakes, not all.
    int out[2];
    assert(!pipe(out));
    pid_t pid[4];
    for (int i = 0; i < 4; i++)
        if (!(pid[i] = fork())) {
            int mine = epoll_create1(0);
            e.events = EPOLLIN | EPOLLEXCLUSIVE;
            assert(!epoll_ctl(mine, EPOLL_CTL_ADD, fd, &e));
            assert(write(out[1], "r", 1) == 1);
            assert(epoll_wait(mine, &e, 1, -1) == 1);
            assert(write(out[1], "w", 1) == 1);
            pause();
        }
    char c[4];
    for (int i = 0; i < 4; i++)
        assert(read(out[0], c, 1) == 1 && *c == 'r');
    usleep(100000);
    assert(!eventfd_write(fd, 1));
    assert(read(out[0], c, 1) == 1 && *c == 'w');
    usleep(100000);
    fcntl(out[0], F_SETFL, O_NONBLOCK);
    assert(read(out[0], c, 4) < 3);
    for (int i = 0; i < 4; i++) {
        kill(pid[i], SIGKILL);
        waitpid(pid[i], NULL, 0);
    }
    close(out[0]);
    close(out[1]);
    close(self);
    close(fd);
}

static void errors(void)
{
    struct epoll_event e = {.events = EPOLLIN};
    int fd = eventfd(0, 0), file = open("/tmp/epolledge", O_CREAT | O_RDWR, 0600);
    ep = epoll_create1(0);
    FAIL(epoll_create1(1), EINVAL);
    FAIL(epoll_ctl(ep, EPOLL_CTL_ADD, file, &e), EPERM);
    FAIL(epoll_ctl(ep, EPOLL_CTL_ADD, 999, &e), EBADF);
    FAIL(epoll_ctl(fd, EPOLL_CTL_ADD, ep, &e), EINVAL);
    FAIL(epoll_ctl(ep, 9, fd, &e), EINVAL);
    FAIL(epoll_ctl(ep, EPOLL_CTL_MOD, fd, &e), ENOENT);
    FAIL(epoll_ctl(ep, EPOLL_CTL_DEL, fd, &e), ENOENT);
    FAIL(epoll_ctl(ep, EPOLL_CTL_ADD, fd, (void *)1), EFAULT);
    assert(!epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e));
    FAIL(epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e), EEXIST);
    assert(!eventfd_write(fd, 1));
    FAIL(epoll_wait(ep, (void *)1, 1, 0), EFAULT);
    FAIL(epoll_wait(ep, &e, 0, 0), EINVAL);
    assert(epoll_wait(ep, &e, 1, 0) == 1);
    // The normal-data aliases that libraries ask for.
    e.events = EPOLLRDNORM | EPOLLWRNORM;
    assert(!epoll_ctl(ep, EPOLL_CTL_MOD, fd, &e));
    int p[2];
    assert(!pipe(p) && write(p[1], "x", 1) == 1);
    assert(!epoll_ctl(ep, EPOLL_CTL_DEL, fd, NULL));
    assert(!epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &e));
    assert(epoll_wait(ep, &e, 1, 0) == 1 && e.events == EPOLLRDNORM);
    close(p[0]);
    close(p[1]);
    close(file);
    unlink("/tmp/epolledge");
    close(fd);
    close(ep);
}

// A server drained by several edge-triggered workers loses nothing.
static void workers(void)
{
    enum { JOBS = 2000 };
    int p[2], done[2];
    assert(!pipe2(p, O_NONBLOCK) && !pipe(done));
    ep = epoll_create1(0);
    ctl(EPOLL_CTL_ADD, p[0], EPOLLIN | EPOLLET | EPOLLONESHOT);
    pid_t pid[3];
    for (int i = 0; i < 3; i++)
        if (!(pid[i] = fork())) {
            close(p[1]);
            for (;;) {
                struct epoll_event e;
                assert(epoll_wait(ep, &e, 1, -1) == 1);
                char c;
                while (read(p[0], &c, 1) == 1)
                    assert(write(done[1], &c, 1) == 1);
                bool end = e.events & EPOLLHUP;
                ctl(EPOLL_CTL_MOD, p[0], EPOLLIN | EPOLLET | EPOLLONESHOT);
                if (end)
                    _exit(0);
            }
        }
    close(done[1]);
    for (int i = 0; i < JOBS; i++)
        assert(write(p[1], "j", 1) == 1);
    close(p[1]);
    int total = 0, n;
    char buf[256];
    while ((n = read(done[0], buf, sizeof buf)) > 0)
        total += n;
    assert(total == JOBS);
    for (int i = 0; i < 3; i++)
        reap(pid[i]);
    close(p[0]);
    close(done[0]);
    close(ep);
}

int main(void)
{
    alarm(25);
    errors();
    pipes();
    sockets(SOCK_STREAM);
    sockets(SOCK_DGRAM);
    counters();
    rotation();
    ring_poll();
    faults();
    terminals();
    exclusive();
    workers();
    puts("epolledge ok");
}
