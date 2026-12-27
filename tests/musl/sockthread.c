// Synchronize on actual kernel enqueue before close, exit_group or remap.
// A duplicated description stays alive while its original slot is reused.
#include "unix.h"
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/syscall.h>

enum { ACCEPT, RECV, SEND, VECTOR, CONTROL, WAIT };
static int sv[2], op;
static atomic_int tid;
static char *page;
static pthread_t thread;

static void *block(void *unused)
{
    (void)unused;
    char b[8];
    socklen_t len = sizeof(struct sockaddr_un);
    struct iovec v[] = {{b, 1}, {page, 1}};
    struct msghdr h = {.msg_iov = v, .msg_iovlen = 2};
    if (op == CONTROL) {
        h.msg_iovlen = 1;
        h.msg_control = page;
        h.msg_controllen = 64;
    }
    tid = syscall(SYS_gettid);
    int rc;
    switch (op) {
    case ACCEPT:
        rc = accept(sv[0], (struct sockaddr *)page, &len);
        break;
    case SEND:
        rc = send(sv[0], page, 1, 0);
        break;
    case RECV:
        rc = recv(sv[0], page, 1, 0);
        break;
    case WAIT:
        rc = recv(sv[0], page, 2, MSG_WAITALL);
        break;
    default:
        rc = recvmsg(sv[0], &h, 0);
        break;
    }
    return (void *)(long)(rc < 0 ? -errno : rc);
}

static void start(int kind)
{
    op = kind;
    tid = 0;
    if (op == ACCEPT) {
        struct sockaddr_un a = ABSTRACT;
        sv[0] = endpoint(SOCK_STREAM);
        assert(!bind(sv[0], SA(a), 6) && !listen(sv[0], 1));
        sv[1] = -1;
    } else {
        pair(SOCK_STREAM, sv);
        if (op == SEND) {
            static char buf[212992];
            assert(write(sv[0], buf, sizeof buf) == sizeof buf);
        }
        if (op == WAIT)
            assert(write(sv[1], "a", 1) == 1);
    }
    assert(!pthread_create(&thread, NULL, block, NULL));
    while (!tid || syscall(10001, tid) != 1)
        sched_yield();
}

static void finish(long result)
{
    void *ret;
    assert(!pthread_join(thread, &ret) && (long)ret == result);
    close(sv[0]);
    if (sv[1] >= 0)
        close(sv[1]);
}

int main(void)
{
    page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(page != MAP_FAILED);
    for (int i = ACCEPT; i <= SEND; i++) {
        start(i);
        assert(!close(sv[0]));
        finish(-EBADF);
        start(i);
        int d = dup(sv[0]);
        assert(d >= 0 && !close(sv[0]) && dup2(d, sv[0]) == sv[0]);
        close(d);
        finish(-EBADF);
        pid_t child = fork();
        assert(child >= 0);
        if (!child) {
            start(i);
            _exit(0);
        }
        reap(child);
        assert(syscall(10003) == 1);
    }
    for (int i = ACCEPT; i <= WAIT; i++) {
        start(i);
        assert(mmap(page, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1,
                    0) == page);
        finish(i == WAIT ? 1 : -EFAULT);
        assert(!*page);
    }
    start(ACCEPT);
    assert(!shutdown(sv[0], SHUT_RD));
    finish(-EINVAL);
    start(WAIT);
    assert(write(sv[1], "b", 1) == 1);
    finish(2);
    assert(!memcmp(page, "ab", 2));
    start(SEND);
    char c;
    assert(read(sv[1], &c, 1) == 1);
    finish(1);
    assert(!munmap(page, 4096));
    puts("sockthread ok");
}
