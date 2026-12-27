// System calls whose user memory is not resident. Every scenario runs twice:
// setup writes inputs into its pages, then the pages are made cold and the
// same function checks that calls neither fail nor act twice. Used by cold.c
// (untouched anonymous memory) and ext4_cold.c (pages only on the disk).
#pragma once
#include "uring.h"
#include <assert.h>
#include <poll.h>
#include <pty.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>

#define PAGE 4096UL
#define COLD_BASE ((char *)0x20000000)
#define COLD_PAGES 1000UL // 100 for each scenario
static char *next_page;
static bool hot; // setup pass
static const char *scratch = "/scratch"; // a file name on the file system under test

// The next n pages of the area, the same ones in both passes.
static void *pages(size_t n)
{
    char *p = next_page;
    next_page += n * PAGE;
    assert(next_page <= COLD_BASE + COLD_PAGES * PAGE);
    return p;
}

static int lowest(void)
{
    int fd = dup(0);
    assert(fd >= 0);
    close(fd);
    return fd;
}

// Input text that crosses a page boundary.
static char *text(void)
{
    char *p = (char *)pages(2) + PAGE - 3;
    if (hot)
        memcpy(p, "abcdef", 6);
    return p;
}

static void pipes(void)
{
    char *in = text(), *out = (char *)pages(2) + PAGE - 3, *a = pages(1), *b = pages(1);
    struct iovec *rv = pages(1), *wv = pages(1);
    int *made = pages(1), *fds = pages(1);
    if (hot) {
        rv[0] = (struct iovec){a, 2};
        rv[1] = (struct iovec){b, 10};
        wv[0] = (struct iovec){in, 5};
        wv[1] = (struct iovec){in + 5, 1};
        return;
    }
    int before = lowest(), p[2];
    assert(!pipe2(made, O_NONBLOCK) && made[0] == before);
    p[0] = made[0];
    p[1] = made[1];
    assert(write(p[1], in, 6) == 6 && read(p[0], out, 100) == 6 && !memcmp(out, "abcdef", 6));
    assert(read(p[0], out, 1) == -1 && errno == EAGAIN);
    assert(writev(p[1], wv, 2) == 6 && readv(p[0], rv, 2) == 6);
    assert(!memcmp(a, "ab", 2) && !memcmp(b, "cdef", 4) && read(p[0], out, 1) == -1);
    assert(ioctl(p[0], 0x541B, fds) == 0 && *fds == 0); // FIONREAD
    close(p[0]);
    close(p[1]);
    assert(lowest() == before && !socketpair(AF_UNIX, SOCK_STREAM, 0, (int *)pages(1)));
    close(before);
    close(before + 1);
}

static void sockets(void)
{
    char *in = text(), *in2 = text(), *a = pages(1), *b = pages(1), *control = pages(1);
    struct msghdr *out = pages(1), *into = pages(1);
    struct iovec *v = pages(1), *rv = pages(1);
    struct mmsghdr *many = (void *)((char *)pages(2) + PAGE - sizeof *many * 2), *got = pages(1);
    char *rights = pages(1);
    struct sockaddr_un *peer = pages(1), *own = pages(1);
    socklen_t *len = pages(1);
    if (hot) {
        v[0] = (struct iovec){in, 6};
        v[1] = (struct iovec){in2, 6};
        *out = (struct msghdr){.msg_iov = v, .msg_iovlen = 2, .msg_control = rights, .msg_controllen = CMSG_SPACE(4)};
        struct cmsghdr *c = (void *)rights;
        *c = (struct cmsghdr){.cmsg_len = CMSG_LEN(4), .cmsg_level = SOL_SOCKET, .cmsg_type = SCM_RIGHTS};
        memset(CMSG_DATA(c), 0, 4); // descriptor 0
        rv[0] = (struct iovec){a, 6};
        rv[1] = (struct iovec){b, 100};
        *into = (struct msghdr){.msg_iov = rv, .msg_iovlen = 2, .msg_control = control, .msg_controllen = CMSG_SPACE(4)};
        for (int i = 0; i < 4; i++) {
            many[i] = (struct mmsghdr){.msg_hdr = {.msg_iov = v + i % 2, .msg_iovlen = 1}};
            got[i] = (struct mmsghdr){.msg_hdr = {.msg_iov = rv + 1, .msg_iovlen = 1}};
        }
        *own = (struct sockaddr_un){AF_UNIX, "\0coldtest"};
        *len = sizeof *peer;
        return;
    }
    int s[2], base = lowest();
    assert(!socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0, s));
    assert(syscall(SYS_sendmsg, s[0], out, 0) == 12 && syscall(SYS_recvmsg, s[1], into, 0) == 12);
    assert(!memcmp(a, "abcdef", 6) && !memcmp(b, "abcdef", 6));
    int passed;
    memcpy(&passed, CMSG_DATA((struct cmsghdr *)control), 4);
    assert(passed == base + 2 && lowest() == base + 3); // installed once
    close(passed);
    assert(recv(s[1], a, 10, 0) == -1 && errno == EAGAIN);
    assert(sendmmsg(s[0], many, 4, 0) == 4 && many[3].msg_len == 6);
    assert(recvmmsg(s[1], got, 4, 0, NULL) == 4 && got[0].msg_len == 6 && got[3].msg_len == 6);
    assert(recv(s[1], a, 10, 0) == -1 && errno == EAGAIN);
    assert(sendto(s[0], in, 6, 0, NULL, 0) == 6);
    assert(recvfrom(s[1], pages(1), 10, 0, pages(1), pages(1)) == 6 && recv(s[1], a, 1, 0) == -1);
    close(s[0]);
    close(s[1]);
    int l = socket(AF_UNIX, SOCK_STREAM, 0), c = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(l >= 0 && c >= 0 && !bind(l, (void *)own, 11) && !listen(l, 4) && !connect(c, (void *)own, 11));
    int fd = accept(l, (void *)peer, len);
    assert(fd == c + 1 && peer->sun_family == AF_UNIX && fcntl(l, F_SETFL, O_NONBLOCK) == 0);
    assert(accept(l, NULL, NULL) == -1 && errno == EAGAIN && !getpeername(c, pages(1), len));
    close(fd);
    close(l);
    close(c);
}

static void counters(void)
{
    uint64_t *a = pages(1), *b = pages(1);
    struct epoll_event *ev = pages(1), *got = pages(1);
    struct itimerspec *t = pages(1);
    char *note = pages(1), *line = pages(1);
    struct pollfd *polled = pages(1);
    if (hot) {
        *ev = (struct epoll_event){EPOLLIN | EPOLLET, {.u64 = 77}};
        *t = (struct itimerspec){.it_value = {0, 1000000}};
        *polled = (struct pollfd){0, POLLOUT, 0};
        return;
    }
    int e = eventfd(5, EFD_NONBLOCK), ep = epoll_create1(0);
    assert(e >= 0 && ep >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, e, ev));
    assert(epoll_wait(ep, got, 4, 0) == 1 && got->data.u64 == 77 && epoll_wait(ep, got, 4, 0) == 0);
    assert(read(e, a, 8) == 8 && *a == 5 && read(e, a, 8) == -1 && errno == EAGAIN);
    int f = timerfd_create(CLOCK_MONOTONIC, 0);
    assert(f >= 0 && !timerfd_settime(f, 0, t, NULL) && read(f, b, 8) == 8 && *b == 1);
    int in = inotify_init1(IN_NONBLOCK), dir = open("/", O_RDONLY | O_DIRECTORY);
    assert(in >= 0 && dir >= 0 && inotify_add_watch(in, "/", IN_CREATE) >= 0 && !mkdir("/noted", 0700));
    assert(read(in, note, PAGE) >= 16 && !strcmp(note + 16, "noted") && !rmdir("/noted"));
    assert(read(in, note, PAGE) == -1 && errno == EAGAIN);
    int m, s;
    assert(!openpty(&m, &s, NULL, NULL, NULL) && write(m, "typed\n", 6) == 6);
    assert(read(s, line, 100) == 6 && !memcmp(line, "typed\n", 6));
    polled->fd = m;
    int close_list[] = {e, ep, f, in, dir, m, s};
    for (int i = 0; i < 7; i++)
        close(close_list[i]);
}

// Regular files: offsets advance once, also when the buffer is itself mapped
// from the file that is being written.
static void files(void)
{
    char *in = text(), *out = (char *)pages(3) + PAGE - 3, *name = pages(1), *dir = pages(1), *big = pages(40);
    struct iovec *v = pages(1);
    off_t *at = pages(1), *to = pages(1);
    char *again = pages(40);
    struct stat *st = pages(1);
    if (hot) {
        snprintf(name, PAGE, "%s", scratch);
        for (unsigned i = 0; i < 40; i++)
            memset(big + i * PAGE, 'A' + (int)i, PAGE);
        v[0] = (struct iovec){big, 39 * PAGE};
        *at = PAGE;
        *to = 3;
        return;
    }
    int fd = open(name, O_RDWR | O_CREAT | O_TRUNC, 0600), p[2];
    assert(fd >= 0 && write(fd, in, 6) == 6 && lseek(fd, 0, SEEK_CUR) == 6);
    assert(pread(fd, out, 2 * PAGE, 0) == 6 && !memcmp(out, "abcdef", 6) && !fstat(fd, st) && st->st_size == 6);
    assert(!lseek(fd, 0, SEEK_SET) && writev(fd, v, 1) == (ssize_t)(39 * PAGE) && lseek(fd, 0, SEEK_CUR) == (off_t)(39 * PAGE));
    assert(!lseek(fd, 0, SEEK_SET) && read(fd, again, 40 * PAGE) == (ssize_t)(39 * PAGE));
    for (unsigned i = 0; i < 39; i++)
        assert(again[i * PAGE] == (char)('A' + i) && again[i * PAGE + PAGE - 1] == (char)('A' + i));
    assert(!pipe(p) && splice(fd, at, p[1], NULL, 100, 0) == 100 && *at == PAGE + 100);
    assert(read(p[0], out, 200) == 100 && out[0] == 'B' && out[99] == 'B');
    assert(sendfile(p[1], fd, to, 10) == 10 && *to == 13 && read(p[0], out, 200) == 10 && out[0] == 'A');
    assert(vmsplice(p[1], &(struct iovec){big + 39 * PAGE, 50}, 1, 0) == 50 && read(p[0], out, 60) == 50 && out[1] == 'A' + 39);
    int list = open("/", O_RDONLY | O_DIRECTORY);
    long n = syscall(SYS_getdents64, list, dir, PAGE);
    assert(list >= 0 && n > 0 && !syscall(SYS_getdents64, list, dir, PAGE));
    close(p[0]);
    close(p[1]);
    close(list);
    close(fd);
    assert(!unlink(name));
}

static void rings(void)
{
    char *in = text(), *a = pages(1), *b = pages(1), *c = pages(1), *name = pages(1), *buffer = pages(2);
    struct iovec *v = pages(1), *fixed = pages(1);
    struct msghdr *h = pages(1);
    int64_t *wait = pages(1);
    struct open_how { uint64_t f, m, r; } *unused = pages(1);
    struct stat *st = pages(1);
    (void)unused;
    if (hot) {
        v[0] = (struct iovec){b, 3};
        v[1] = (struct iovec){b + 100, 3};
        *h = (struct msghdr){.msg_iov = v, .msg_iovlen = 2};
        wait[1] = 5000000;
        snprintf(name, PAGE, "%s", scratch);
        *fixed = (struct iovec){buffer, 2 * PAGE};
        return;
    }
    struct ring r;
    int s[2];
    assert(!ring_open(&r, 8, 0, 0) && !socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0, s));
#define AT(x) ((uint64_t)(uintptr_t)(x))
    int fd = one(&r, (struct sqe){.op = 18, .fd = AT_FDCWD, .addr = AT(name), .len = 0600, .opflags = O_CREAT | O_RDWR});
    assert(fd >= 0);
    assert(one(&r, (struct sqe){.op = 23, .fd = fd, .addr = AT(in), .len = 6}) == 6);
    assert(one(&r, (struct sqe){.op = 22, .fd = fd, .addr = AT(a), .len = 100}) == 6 && !memcmp(a, "abcdef", 6));
    assert(one(&r, (struct sqe){.op = 1, .fd = fd, .addr = AT(v), .len = 2}) == 6 && !memcmp(b + 100, "def", 3));
    memset(b, 0, 200);
    assert(write(s[0], "123456", 6) == 6 && one(&r, (struct sqe){.op = 10, .fd = s[1], .addr = AT(h), .len = 1}) == 6);
    assert(!memcmp(b, "123", 3) && !memcmp(b + 100, "456", 3) && read(s[1], a, 1) == -1);
    assert(write(s[0], "once", 4) == 4 && one(&r, (struct sqe){.op = 27, .fd = s[1], .addr = AT(c), .len = 9}) == 4);
    assert(!memcmp(c, "once", 4) && read(s[1], a, 1) == -1 && errno == EAGAIN);
    assert(one(&r, (struct sqe){.op = 11, .fd = -1, .addr = AT(wait), .len = 1}) == -ETIME);
    assert(!syscall(427, r.fd, 0, fixed, 1));
    assert(one(&r, (struct sqe){.op = 4, .fd = fd, .addr = AT(buffer + PAGE - 2), .len = 6}) == 6 && !memcmp(buffer + PAGE, "cdef", 4));
    assert(one(&r, (struct sqe){.op = 21, .fd = AT_FDCWD, .addr = AT(name), .off = AT(st), .len = 0x7ff}) == 0);
    close(fd);
    close(s[0]);
    close(s[1]);
    ring_close(&r);
    assert(!unlink(scratch));
}

static void queues(void)
{
    struct { long type; char text[64]; } *in = pages(1), *out = pages(1);
    struct sembuf *ops = pages(1);
    unsigned short *v = pages(1), *all = pages(1);
    if (hot) {
        in->type = 3;
        strcpy(in->text, "queued");
        *ops = (struct sembuf){0, -1, 0};
        v[0] = 2;
        return;
    }
    int q = msgget(IPC_PRIVATE, 0600), s = semget(IPC_PRIVATE, 1, 0600);
    assert(q >= 0 && s >= 0 && !msgsnd(q, in, 7, 0) && msgrcv(q, out, 64, 0, 0) == 7 && !strcmp(out->text, "queued"));
    assert(msgrcv(q, out, 64, 0, IPC_NOWAIT) == -1 && errno == ENOMSG && !msgctl(q, IPC_RMID, NULL));
    assert(!semctl(s, 0, SETALL, v) && !semop(s, ops, 1) && !semctl(s, 0, GETALL, all) && all[0] == 1);
    assert(!semctl(s, 0, IPC_RMID));
}
