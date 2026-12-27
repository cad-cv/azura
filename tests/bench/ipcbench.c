// Two-party latencies and bandwidth for make bench-linux: pipes, Unix and TCP
// sockets, futexes, context switches and threads. The -1cpu lines pin both
// sides to one core, -2cpu to two, the rest leaves placement to the kernel.
#include "bench.h"
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sys/socket.h>

#define FUTEX_WAIT_PRIVATE 128
#define FUTEX_WAKE_PRIVATE 129

static _Alignas(16) char buf[65536];
static int out, in; // The parent writes to out and reads from in.
static int word;

static void move(int f, int writing, size_t n)
{
    for (size_t done = 0; done < n;) {
        ssize_t r = writing ? write(f, buf, n - done) : read(f, buf, n - done);
        check(r > 0, "transfer");
        done += r;
    }
}
static void round_trip(void)
{
    move(out, 1, 1);
    move(in, 0, 1);
}
static void push(void) { move(out, 1, sizeof buf); }

// Fills fds with parent write, parent read, child read, child write.
static void connect_pair(int kind, int *f)
{
    int a[2], b[2];
    if (kind == 'p') {
        check(!pipe(a) && !pipe(b), "pipe");
        f[0] = a[1], f[1] = b[0], f[2] = a[0], f[3] = b[1];
        return;
    }
    if (kind == 'u')
        check(!socketpair(AF_UNIX, SOCK_STREAM, 0, a), "socketpair");
    else {
        struct sockaddr_in at = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        socklen_t len = sizeof at;
        int l = socket(AF_INET, SOCK_STREAM, 0), one = 1;
        check(l >= 0 && !bind(l, (void *)&at, len) && !listen(l, 1) && !getsockname(l, (void *)&at, &len), "listen");
        a[0] = socket(AF_INET, SOCK_STREAM, 0);
        check(!connect(a[0], (void *)&at, len), "connect");
        a[1] = accept(l, 0, 0);
        check(a[1] >= 0, "accept");
        close(l);
        for (int i = 0; i < 2; i++)
            setsockopt(a[i], IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    }
    f[0] = f[1] = a[0], f[2] = f[3] = a[1];
}

static void pair(const char *name, int kind, int bulk, int cpu, int peer)
{
    int f[4];
    if (peer != cpu && cores() < 3)
        return;
    connect_pair(kind, f);
    pid_t pid = fork();
    if (!pid) {
        pin(peer);
        close(f[0]);
        close(f[1]);
        ssize_t n;
        while ((n = read(f[2], buf, bulk ? sizeof buf : 1)) > 0)
            if (!bulk)
                check(write(f[3], buf, 1) == 1, "echo");
        _exit(0);
    }
    pin(cpu);
    close(f[2]);
    if (f[3] != f[2])
        close(f[3]);
    out = f[0], in = f[1];
    run(name, bulk ? push : round_trip, 1);
    close(f[0]);
    if (f[1] != f[0])
        close(f[1]);
    reap(pid);
    pin(-1);
}

static void wait_for(int value)
{
    int seen;
    while ((seen = __atomic_load_n(&word, __ATOMIC_ACQUIRE)) != value)
        syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, seen, 0, 0, 0);
}
static void set(int value)
{
    __atomic_store_n(&word, value, __ATOMIC_RELEASE);
    syscall(SYS_futex, &word, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0);
}
static void *futex_peer(void *cpu)
{
    pin((long)cpu);
    for (;;) {
        int seen;
        while ((seen = __atomic_load_n(&word, __ATOMIC_ACQUIRE)) == 0)
            syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, 0, 0, 0, 0);
        if (seen == 2)
            return 0;
        set(0);
    }
}
static void futex_trip(void)
{
    set(1);
    wait_for(0);
}
static void futex_pair(const char *name, long cpu, long peer)
{
    pthread_t t;
    if (peer != cpu && cores() < 3)
        return;
    word = 0;
    check(!pthread_create(&t, 0, futex_peer, (void *)peer), "thread");
    pin(cpu);
    run(name, futex_trip, 1);
    set(2);
    pthread_join(t, 0);
    pin(-1);
}
static void futex_wake(void) { syscall(SYS_futex, &word, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0); }

static void *nothing(void *p) { return p; }
static void thread(void)
{
    pthread_t t;
    check(!pthread_create(&t, 0, nothing, 0) && !pthread_join(t, 0), "thread");
}

// Two processes on one core that only yield to each other.
static void yield(void) { sched_yield(); }
static void switches(void)
{
    pid_t pid = fork();
    pin(1);
    if (!pid)
        for (;;)
            sched_yield();
    run("yield-switch-1cpu", yield, 1);
    kill(pid, SIGKILL);
    waitpid(pid, 0, 0);
    pin(-1);
}

int main(void)
{
    memset(buf, 1, sizeof buf);
    signal(SIGPIPE, SIG_IGN);
    pair("pipe-roundtrip", 'p', 0, -1, -1);
    pair("pipe-roundtrip-1cpu", 'p', 0, 1, 1);
    pair("pipe-roundtrip-2cpu", 'p', 0, 1, 2);
    pair("pipe-send-64k", 'p', 1, -1, -1);
    pair("unix-roundtrip", 'u', 0, -1, -1);
    pair("unix-send-64k", 'u', 1, -1, -1);
    pair("tcp-roundtrip", 't', 0, -1, -1);
    pair("tcp-send-64k", 't', 1, -1, -1);
    futex_pair("futex-roundtrip", -1, -1);
    futex_pair("futex-roundtrip-1cpu", 1, 1);
    futex_pair("futex-roundtrip-2cpu", 1, 2);
    run("futex-wake-nobody", futex_wake, 1);
    run("thread-create-join", thread, 1);
    switches();
    return 0;
}
