// sendmmsg and recvmmsg: counts, partial results, blocking, timeouts and
// interruption. Every expectation also holds on Linux, where this runs.
#include "unix.h"
#include <sys/syscall.h>
#include <time.h>

#ifdef __x86_64__
_Static_assert(SYS_recvmmsg == 299 && SYS_sendmmsg == 307 && sizeof(struct mmsghdr) == 64, "ABI");
#else
_Static_assert(SYS_recvmmsg == 243 && SYS_sendmmsg == 269 && sizeof(struct mmsghdr) == 64, "ABI");
#endif

// musl loops over sendmsg instead of using the batched call.
static int sendbatch(int fd, struct mmsghdr *vec, unsigned n, unsigned flags)
{
    return syscall(SYS_sendmmsg, fd, vec, n, flags);
}

static int recvbatch(int fd, struct mmsghdr *vec, unsigned n, unsigned flags, struct timespec *t)
{
    return syscall(SYS_recvmmsg, fd, vec, n, flags, t);
}

enum { N = 6 };
static char data[N][32];
static struct iovec v[N];
static struct mmsghdr m[N];

static void reset(unsigned size)
{
    memset(m, 0, sizeof m);
    for (int i = 0; i < N; i++) {
        v[i] = (struct iovec){data[i], size};
        m[i].msg_hdr.msg_iov = &v[i];
        m[i].msg_hdr.msg_iovlen = 1;
        m[i].msg_len = 99;
    }
}

static void handler(int sig) { (void)sig; }

static double since(struct timespec *t)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec - t->tv_sec + (now.tv_nsec - t->tv_nsec) / 1e9;
}

static void later(int fd, const char *s, int count, int ms)
{
    if (fork())
        return;
    for (int i = 0; i < count; i++) {
        usleep(ms * 1000);
        assert(send(fd, s, strlen(s), 0) == (ssize_t)strlen(s));
    }
    _exit(0);
}

// Signal the parent until told otherwise, so none can come too early.
static pid_t nag(void)
{
    pid_t parent = getpid(), pid = fork();
    while (!pid) {
        usleep(40000);
        kill(parent, SIGUSR1);
    }
    return pid;
}

static void hush(pid_t pid)
{
    kill(pid, SIGKILL);
    while (waitpid(pid, NULL, 0) != pid) {}
}

static void batches(int type)
{
    int sv[2];
    pair(type, sv);
    reset(3);
    for (int i = 0; i < N; i++)
        memcpy(data[i], (char[]){'a' + i, 'b', 'c'}, 3);
    assert(sendbatch(sv[0], m, N, 0) == N);
    for (int i = 0; i < N; i++)
        assert(m[i].msg_len == 3);
    if (type != SOCK_STREAM) {
        reset(sizeof data[0]);
        memset(data, 0, sizeof data);
        assert(recvbatch(sv[1], m, 2, 0, NULL) == 2);
        assert(m[0].msg_len == 3 && m[1].msg_len == 3 && m[2].msg_len == 99);
        assert(data[0][0] == 'a' && data[1][0] == 'b');
        // Fewer than asked for without blocking.
        assert(recvbatch(sv[1], m, N, MSG_DONTWAIT, NULL) == N - 2 && data[0][0] == 'c');
        FAIL(recvbatch(sv[1], m, N, MSG_DONTWAIT, NULL), EAGAIN);
        // WAITFORONE blocks for the first message only.
        later(sv[0], "one", 1, 30);
        assert(recvbatch(sv[1], m, N, MSG_WAITFORONE, NULL) == 1 && m[0].msg_len == 3);
        reap(-1);
        // Without it the call collects until the vector is full.
        later(sv[0], "seq", 3, 15);
        assert(recvbatch(sv[1], m, 3, 0, NULL) == 3 && m[2].msg_len == 3);
        reap(-1);
        // The timeout is examined after each message and written back.
        struct timespec t = {0, 40000000}, start;
        clock_gettime(CLOCK_MONOTONIC, &start);
        later(sv[0], "tick", 4, 25);
        int n = recvbatch(sv[1], m, 4, 0, &t);
        assert(n >= 1 && n < 4 && !t.tv_sec && !t.tv_nsec && since(&start) >= 0.04);
        reap(-1);
        assert(recvbatch(sv[1], m, N, MSG_DONTWAIT, NULL) == 4 - n);
        t = (struct timespec){100, 0};
        assert(send(sv[0], "x", 1, 0) == 1 && recvbatch(sv[1], m, 1, 0, &t) == 1);
        assert(t.tv_sec == 99 && t.tv_nsec > 0);
        t.tv_nsec = 1000000000;
        FAIL(recvbatch(sv[1], m, 1, 0, &t), EINVAL);
        FAIL(syscall(SYS_recvmmsg, sv[1], m, 1, 0, 1), EFAULT);
        // A signal after the first message returns the count, before it EINTR.
        struct sigaction act = {.sa_handler = handler};
        sigaction(SIGUSR1, &act, NULL);
        pid_t noisy;
        noisy = nag();
        assert(send(sv[0], "x", 1, 0) == 1);
        assert(recvbatch(sv[1], m, 2, 0, NULL) == 1);
        hush(noisy);
        // Linux keeps the interruption as a pending socket error.
        int error;
        getsockopt(sv[1], SOL_SOCKET, SO_ERROR, &error, &(socklen_t){sizeof error});
        noisy = nag();
        FAIL(recvbatch(sv[1], m, 2, 0, NULL), EINTR);
        hush(noisy);
    }
    close(sv[0]);
    close(sv[1]);
}

static void partial(void)
{
    int sv[2];
    pair(SOCK_DGRAM, sv);
    reset(3);
    // The bad third message ends the batch but not its predecessors.
    v[2].iov_base = (void *)1;
    assert(sendbatch(sv[0], m, N, 0) == 2 && m[1].msg_len == 3 && m[2].msg_len == 99);
    FAIL(sendbatch(sv[0], m + 2, 1, 0), EFAULT);
    assert(sendbatch(sv[0], m, 0, 0) == 0);
    FAIL(sendbatch(-1, m, 1, 0), EBADF);
    int file = open("/dev/null", O_RDONLY);
    FAIL(recvbatch(file, m, 1, 0, NULL), ENOTSOCK);
    close(file);
    reset(8);
    assert(recvbatch(sv[1], m, N, MSG_DONTWAIT, NULL) == 2);
    // A writer that fills the queue sleeps in the middle of its batch.
    enum { BIG = 64 };
    static struct mmsghdr many[BIG];
    for (int i = 0; i < BIG; i++)
        many[i] = m[0];
    pid_t pid = fork();
    if (!pid)
        _exit(sendbatch(sv[0], many, BIG, 0) != BIG);
    for (int i = 0; i < BIG; i++) {
        if (i == 5)
            usleep(20000);
        assert(recv(sv[1], data[1], sizeof data[1], 0) == 8);
    }
    reap(pid);
    close(sv[0]);
    close(sv[1]);
}

// Descriptors travel in the middle of a batch.
static void rights(void)
{
    int sv[2], p[2];
    pair(SOCK_DGRAM, sv);
    assert(!pipe(p));
    reset(1);
    char ctl[CMSG_SPACE(4)] = {0}, in[N][CMSG_SPACE(4)] = {0};
    m[1].msg_hdr.msg_control = ctl;
    m[1].msg_hdr.msg_controllen = sizeof ctl;
    struct cmsghdr *c = CMSG_FIRSTHDR(&m[1].msg_hdr);
    *c = (struct cmsghdr){.cmsg_len = CMSG_LEN(4), .cmsg_level = SOL_SOCKET, .cmsg_type = SCM_RIGHTS};
    memcpy(CMSG_DATA(c), &p[1], 4);
    assert(sendbatch(sv[0], m, 3, 0) == 3);
    reset(1);
    for (int i = 0; i < N; i++) {
        m[i].msg_hdr.msg_control = in[i];
        m[i].msg_hdr.msg_controllen = sizeof in[i];
    }
    assert(recvbatch(sv[1], m, 3, MSG_CMSG_CLOEXEC, NULL) == 3);
    assert(!m[0].msg_hdr.msg_controllen && m[1].msg_hdr.msg_controllen && !m[2].msg_hdr.msg_controllen);
    int fd;
    memcpy(&fd, CMSG_DATA(CMSG_FIRSTHDR(&m[1].msg_hdr)), 4);
    assert(fcntl(fd, F_GETFD) == FD_CLOEXEC && write(fd, "z", 1) == 1);
    char b;
    assert(read(p[0], &b, 1) == 1 && b == 'z');
    close(fd);
    close(p[0]);
    close(p[1]);
    close(sv[0]);
    close(sv[1]);
}

int main(void)
{
    alarm(25);
    batches(SOCK_DGRAM);
    batches(SOCK_SEQPACKET);
    batches(SOCK_STREAM);
    partial();
    rights();
    puts("sockbatch ok");
}
