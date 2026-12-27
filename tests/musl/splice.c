// splice, tee, vmsplice, copy_file_range, sendfile to pipes and sockets,
// preadv2, pwritev2, packet pipes and F_SETPIPE_SZ on tmpfs.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("splice line %d errno %d\n", __LINE__, errno); return 1; } } while (0)
#define FAILS(x, e) CHECK((x) == -1 && errno == (e))
static char data[200000], got[200000];
static volatile int alarms;
static void on_alarm(int s) { (void)s; alarms++; }

static long pv2(int nr, int fd, const struct iovec *v, int n, long off, int flags)
{
    return syscall(nr, fd, v, n, off, 0, flags);
}

static int packets(void)
{
    int p[2];
    CHECK(!pipe2(p, O_DIRECT | O_NONBLOCK) && (fcntl(p[1], F_GETFL) & O_DIRECT));
    CHECK(write(p[1], "hello", 5) == 5 && write(p[1], "world!", 6) == 6);
    CHECK(read(p[0], got, 3) == 3 && !memcmp(got, "hel", 3));
    CHECK(read(p[0], got, 100) == 6 && !memcmp(got, "world!", 6));
    FAILS(read(p[0], got, 1), EAGAIN);
    CHECK(write(p[1], data, 5000) == 5000);
    CHECK(read(p[0], got, 8192) == 4096 && read(p[0], got, 8192) == 904);
    int n = 0;
    while (write(p[1], "x", 1) == 1)
        n++;
    CHECK(n == 16 && errno == EAGAIN);
    struct pollfd f = {p[1], POLLOUT, 0};
    CHECK(!poll(&f, 1, 0));
    CHECK(!fcntl(p[1], F_SETFL, O_NONBLOCK) && write(p[1], "yz", 2) == 2);
    for (int i = 0; i < 15; i++)
        CHECK(read(p[0], got, 100) == 1);
    CHECK(read(p[0], got, 100) == 1 && read(p[0], got, 100) == 2);
    CHECK(!close(p[0]) && !close(p[1]));
    return 0;
}

static int sizes(void)
{
    int p[2];
    CHECK(!pipe2(p, O_NONBLOCK) && fcntl(p[0], F_GETPIPE_SZ) == 65536);
    CHECK(fcntl(p[1], F_SETPIPE_SZ, 100000) == 131072 && fcntl(p[0], F_GETPIPE_SZ) == 131072);
    CHECK(write(p[1], data, 100) == 100 && read(p[0], got, 100) == 100);
    CHECK(write(p[1], data, sizeof data) == 131072);
    FAILS(fcntl(p[1], F_SETPIPE_SZ, 65536), EBUSY);
    CHECK(read(p[0], got, 130000) == 130000 && !memcmp(got, data, 130000));
    CHECK(fcntl(p[1], F_SETPIPE_SZ, 1) == 4096);
    CHECK(write(p[1], data, 9000) == 4096 - 1072);
    CHECK(read(p[0], got, 9000) == 4096 && !memcmp(got, data + 130000, 1072) && !memcmp(got + 1072, data, 3024));
    CHECK(fcntl(p[1], F_SETPIPE_SZ, 1 << 20) == 1 << 20);
    FAILS(fcntl(p[1], F_SETPIPE_SZ, (1 << 20) + 1), EPERM);
    FAILS(fcntl(0, F_GETPIPE_SZ), EBADF);
    CHECK(!close(p[0]) && !close(p[1]));
    return 0;
}

static int moves(void)
{
    int p[2], q[2], s[2];
    int in = open("/tmp/in", O_CREAT | O_RDWR | O_TRUNC, 0600), out = open("/tmp/out", O_CREAT | O_RDWR | O_TRUNC, 0600);
    CHECK(in >= 0 && out >= 0 && write(in, data, sizeof data) == sizeof data);
    CHECK(!pipe(p) && !pipe(q) && !socketpair(AF_UNIX, SOCK_STREAM, 0, s));
    off_t from = 1000, to = 5;
    CHECK(splice(in, &from, p[1], NULL, 1 << 20, 0) == 65536 && from == 66536);
    CHECK(lseek(in, 0, SEEK_CUR) == sizeof data);
    FAILS(splice(in, &from, p[1], NULL, 1, SPLICE_F_NONBLOCK), EAGAIN);
    CHECK(tee(p[0], q[1], 10000, 0) == 10000 && read(q[0], got, sizeof got) == 10000 && !memcmp(got, data + 1000, 10000));
    CHECK(splice(p[0], NULL, out, &to, 20000, SPLICE_F_MOVE) == 20000 && to == 20005);
    CHECK(pread(out, got, sizeof got, 5) == 20000 && !memcmp(got, data + 1000, 20000));
    CHECK(splice(p[0], NULL, q[1], NULL, 1 << 20, 0) == 45536);
    CHECK(splice(q[0], NULL, s[0], NULL, 1 << 20, 0) == 45536);
    int have = 0;
    while (have < 45536) {
        ssize_t n = splice(s[1], NULL, p[1], NULL, 1 << 20, 0);
        CHECK(n > 0 && read(p[0], got + have, n) == n);
        have += n;
    }
    CHECK(!memcmp(got, data + 21000, 45536));
    // Argument errors in the order Linux checks them.
    CHECK(splice(-1, NULL, -1, NULL, 0, 99) == 0);
    FAILS(splice(in, NULL, p[1], NULL, 1, 99), EINVAL);
    FAILS(splice(p[1], NULL, out, NULL, 1, 0), EBADF);
    FAILS(splice(in, NULL, out, NULL, 1, 0), EINVAL);
    FAILS(splice(p[0], &from, out, NULL, 1, 0), ESPIPE);
    FAILS(splice(p[0], NULL, p[1], NULL, 1, 0), EINVAL);
    FAILS(tee(in, p[1], 1, 0), EINVAL);
    FAILS(vmsplice(in, &(struct iovec){data, 1}, 1, 0), EBADF);
    FAILS(splice(p[0], NULL, out, NULL, 1, SPLICE_F_NONBLOCK), EAGAIN);
    struct iovec v[2] = {{data, 3}, {data + 3, 50000}};
    CHECK(vmsplice(p[1], v, 2, 0) == 50003);
    CHECK(vmsplice(p[1], v, 2, SPLICE_F_NONBLOCK) == 15533);
    v[0] = (struct iovec){got, 50003};
    CHECK(vmsplice(p[0], v, 1, 0) == 50003 && !memcmp(got, data, 50003));
    CHECK(read(p[0], got, sizeof got) == 15533);
    // sendfile fills a pipe and a socket, then reports a short count.
    from = 7;
    CHECK(sendfile(p[1], in, &from, sizeof data) == 65536 && from == 65543);
    CHECK(read(p[0], got, 65536) == 65536 && !memcmp(got, data + 7, 65536));
    from = 9;
    CHECK(sendfile(s[0], in, &from, 30000) == 30000 && recv(s[1], got, 30000, MSG_WAITALL) == 30000);
    CHECK(!memcmp(got, data + 9, 30000));
    // A blocked splice wakes for data, restarts and fails with EINTR.
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        usleep(50000);
        _exit(write(p[1], "late", 4) != 4);
    }
    CHECK(splice(p[0], NULL, q[1], NULL, 100, 0) == 4 && read(q[0], got, 100) == 4);
    int status;
    CHECK(wait(&status) == pid && !status);
    sigaction(SIGALRM, &(struct sigaction){.sa_handler = on_alarm}, NULL);
    alarm(1);
    FAILS(splice(p[0], NULL, q[1], NULL, 100, 0), EINTR);
    CHECK(alarms == 1);
    signal(SIGPIPE, SIG_IGN);
    CHECK(!close(q[0]) && write(p[1], "x", 1) == 1);
    FAILS(splice(p[0], NULL, q[1], NULL, 100, 0), EPIPE);
    CHECK(!close(p[1]) && read(p[0], got, 9) == 1 && splice(p[0], NULL, out, NULL, 9, 0) == 0);
    close(p[0]); close(q[1]); close(s[0]); close(s[1]); close(in); close(out);
    return 0;
}

static int copies(void)
{
    int in = open("/tmp/in", O_RDWR), out = open("/tmp/out", O_RDWR | O_TRUNC);
    CHECK(in >= 0 && out >= 0);
    CHECK(copy_file_range(in, NULL, out, NULL, 1 << 30, 0) == sizeof data);
    CHECK(lseek(in, 0, SEEK_CUR) == sizeof data && lseek(out, 0, SEEK_CUR) == sizeof data);
    CHECK(copy_file_range(in, NULL, out, NULL, 10, 0) == 0);
    CHECK(pread(out, got, sizeof got, 0) == sizeof data && !memcmp(got, data, sizeof data));
    off_t a = 100, b = 150;
    FAILS(copy_file_range(in, &a, in, &b, 100, 0), EINVAL);
    b = 200;
    CHECK(copy_file_range(in, &a, in, &b, 100, 0) == 100 && a == 200 && b == 300);
    CHECK(pread(in, got, 100, 200) == 100 && !memcmp(got, data + 100, 100));
    CHECK(pwrite(in, data + 200, 100, 200) == 100);
    FAILS(copy_file_range(in, NULL, out, NULL, 1, 1), EINVAL);
    int app = open("/tmp/out", O_WRONLY | O_APPEND), dir = open("/tmp", O_RDONLY), p[2];
    FAILS(copy_file_range(in, NULL, app, NULL, 1, 0), EBADF);
    FAILS(copy_file_range(dir, NULL, out, NULL, 1, 0), EISDIR);
    CHECK(!pipe(p));
    FAILS(copy_file_range(in, NULL, p[1], NULL, 1, 0), EINVAL);
    int proc = open("/proc/uptime", O_RDONLY);
    a = 0;
    FAILS(copy_file_range(proc, &a, out, NULL, 1, 0), EXDEV);
    a = -1;
    FAILS(copy_file_range(in, &a, out, NULL, 1, 0), EINVAL);
    close(p[0]); close(p[1]); close(app); close(dir); close(proc);
    CHECK(!readahead(in, 0, 4096) && !posix_fadvise(in, 0, 0, POSIX_FADV_WILLNEED));

    struct iovec v[2] = {{got, 10}, {got + 10, 10}};
    CHECK(lseek(in, 5, SEEK_SET) == 5);
    CHECK(pv2(SYS_preadv2, in, v, 2, -1, 0) == 20 && !memcmp(got, data + 5, 20) && lseek(in, 0, SEEK_CUR) == 25);
    CHECK(pv2(SYS_preadv2, in, v, 2, 50, 0) == 20 && !memcmp(got, data + 50, 20) && lseek(in, 0, SEEK_CUR) == 25);
    FAILS(pv2(SYS_preadv2, in, v, 2, 0, 0x4000), EOPNOTSUPP);
    FAILS(pv2(SYS_preadv2, in, v, 2, -2, 0), EINVAL);
    CHECK(!ftruncate(out, 100) && !lseek(out, 0, SEEK_SET));
    CHECK(pv2(SYS_pwritev2, out, v, 2, 0, RWF_APPEND | RWF_DSYNC) == 20 && lseek(out, 0, SEEK_END) == 120);
    CHECK(pread(out, got + 100, 20, 100) == 20 && !memcmp(got + 100, data + 50, 20));
    CHECK(!pipe(p));
    FAILS(pv2(SYS_preadv2, p[0], v, 2, -1, RWF_NOWAIT), EAGAIN);
    FAILS(pv2(SYS_preadv2, p[0], v, 2, 0, 0), ESPIPE);
    CHECK(pv2(SYS_pwritev2, p[1], v, 2, -1, 0) == 20 && pv2(SYS_preadv2, p[0], v, 2, -1, 0) == 20);
    close(p[0]); close(p[1]); close(in); close(out);
    return 0;
}

int main(void)
{
    for (unsigned i = 0; i < sizeof data; i++)
        data[i] = i * 7 + i / 251;
    long before = syscall(10000);
    CHECK(!packets() && !sizes());
    CHECK(syscall(10000) == before);
    CHECK(!moves() && !copies());
    CHECK(!unlink("/tmp/in") && !unlink("/tmp/out"));
    puts("splice ok");
    return 0;
}
