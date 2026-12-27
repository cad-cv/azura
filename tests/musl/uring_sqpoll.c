// SQPOLL: requests that no system call submits, the idle timeout and wakeup
// flag, waiting for room, threads and processes that end with the ring open.
#include "uring.h"
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#define P(x) ((uint64_t)(uintptr_t)(x))
#define FLAGS(r) __atomic_load_n(WORD(r, (r)->p.so.w4), __ATOMIC_SEQ_CST)
#define HEAD(r) __atomic_load_n(WORD(r, (r)->p.so.head), __ATOMIC_ACQUIRE)
static char buf[4096];

static long now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

static int appears(struct ring *r, unsigned n)
{
    for (long end = now() + 5000000; now() < end;)
        if (ready(r) >= n)
            return 1;
    return 0;
}

// What liburing does: store the tail, then look whether anybody watches it.
static void submit(struct ring *r)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (FLAGS(r) & 1)
        syscall(426, r->fd, 1, 0, 2, NULL, 0);
}

static int basics(void)
{
    struct ring r;
    int p[2];
    ring_idle = 60;
    CHECK(!pipe(p) && !ring_open(&r, 8, 2, 0) && (r.p.features & 0x80));
    CHECK(!(FLAGS(&r) & 1));
    long start = now();
    for (int i = 0; i < 200; i++) {
        push(&r, (struct sqe){.op = 23, .flags = LINK, .fd = p[1], .addr = P("ping"), .len = 4, .data = 1});
        push(&r, (struct sqe){.op = 22, .fd = p[0], .addr = P(buf), .len = 9, .data = 2});
        submit(&r);
        CHECK(appears(&r, 2) && pop(&r).res == 4 && pop(&r).res == 4 && !memcmp(buf, "ping", 4));
    }
    printf("200 chains without system calls: %ld us\n", now() - start);
    // It goes to sleep after the timeout and takes nothing until it is woken.
    usleep(200000);
    CHECK(FLAGS(&r) & 1);
    push(&r, (struct sqe){.data = 3});
    usleep(30000);
    CHECK(!ready(&r) && syscall(426, r.fd, 1, 1, 1 | 2, NULL, 0) == 1 && pop(&r).data == 3 && !(FLAGS(&r) & 1));
    // More than fit at once, with IORING_ENTER_SQ_WAIT.
    unsigned done = 0;
    for (unsigned i = 0; i < 100; i++) {
        while (*WORD(&r, r.p.so.tail) - HEAD(&r) == 8)
            CHECK(syscall(426, r.fd, 0, 0, 2 | 4, NULL, 0) == 0);
        push(&r, (struct sqe){.data = i});
        submit(&r);
        while (ready(&r))
            CHECK(pop(&r).data == done++);
    }
    CHECK(!enter(&r, 0, 1));
    while (done < 100) {
        CHECK(appears(&r, 1));
        CHECK(pop(&r).data == done++);
    }
    // A wait that begins before the request can finish.
    push(&r, (struct sqe){.op = 22, .fd = p[0], .addr = P(buf), .len = 9, .data = 4});
    submit(&r);
    CHECK(!ready(&r) && write(p[1], "x", 1) == 1 && !syscall(426, r.fd, 0, 1, 1 | 2, NULL, 0) && pop(&r).res == 1);
    ring_close(&r);
    close(p[0]); close(p[1]);
    return 0;
}

static struct ring shared;
static void *second(void *arg)
{
    usleep(50000); // the first thread is gone by now
    push(&shared, (struct sqe){.op = 22, .fd = *(int *)arg, .addr = P(buf), .len = 9, .data = 1});
    submit(&shared);
    if (!appears(&shared, 1) || pop(&shared).res != 3)
        exit(9);
    exit(0);
}

static int ends(void)
{
    int p[2], status;
    for (int how = 0; how < 4; how++) {
        ring_idle = 1000;
        struct ring *r = &shared;
        CHECK(!pipe(p));
        int s[2];
        CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, s));
        pid_t pid = fork();
        CHECK(pid >= 0);
        if (!pid) {
            if (ring_open(r, 8, 2, 0))
                _exit(1);
            if (!how) {
                static int fd;
                pthread_t t;
                fd = p[0];
                if (write(p[1], "abc", 3) != 3 || pthread_create(&t, NULL, second, &fd))
                    _exit(2);
                pthread_exit(NULL);
            }
            push(r, (struct sqe){.op = 22, .fd = p[0], .addr = P(buf), .len = 9, .data = 1});
            submit(r);
            while (HEAD(r) != 1)
                ;
            if (how == 1) { // the child sees the end of its parent's ring
                pid_t mine = fork();
                if (mine)
                    _exit(mine < 0);
                while (getppid() != 1 && !ready(r))
                    usleep(1000);
                int ok = pop(r).res == -ECANCELED && syscall(426, r->fd, 0, 0, 2, NULL, 0) < 0 && errno == EOWNERDEAD;
                _exit(write(s[1], ok ? "y" : "n", 1) != 1);
            }
            if (how == 2)
                raise(SIGKILL);
            execl("/proc/self/exe", "uring_sqpoll", "nothing", NULL);
            _exit(3);
        }
        CHECK(waitpid(pid, &status, 0) == pid && status == (how == 2 ? SIGKILL : 0));
        char c;
        CHECK(how != 1 || (read(s[0], &c, 1) == 1 && c == 'y'));
        close(p[0]); close(p[1]); close(s[0]); close(s[1]);
    }
    return 0;
}

static int setups(void)
{
    struct ring r;
    ring_idle = 10;
    CHECK(!ring_open(&r, 8, 2 | 1 << 6, 0));
    push(&r, (struct sqe){.data = 1});
    CHECK(enter(&r, 1, 0) == -EBADFD && !syscall(427, r.fd, 12, NULL, 0) && appears(&r, 1));
    ring_close(&r);
    // More rings than the kernel watches.
    static struct ring many[24];
    for (int i = 0; i < 24; i++)
        CHECK(!ring_open(&many[i], 4, 2, 0));
    for (int k = 0; k < 20; k++)
        for (int i = 0; i < 24; i++) {
            push(&many[i], (struct sqe){.data = i});
            submit(&many[i]);
            CHECK(appears(&many[i], 1) && pop(&many[i]).data == (unsigned)i);
        }
    for (int i = 0; i < 24; i++)
        ring_close(&many[i]);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "nothing"))
        return 0;
    setvbuf(stdout, NULL, _IONBF, 0);
    long before = 0;
    for (int i = 0; i < 2; i++) {
        CHECK(!basics() && !ends() && !setups());
        if (!i)
            before = syscall(10000);
    }
    CHECK(syscall(10000) == before);
    puts("uring_sqpoll ok");
    return 0;
}
