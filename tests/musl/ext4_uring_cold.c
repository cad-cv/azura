// Transfers whose user buffer is a file mapping that is only on the disk and
// larger than what the kernel loads ahead: io_uring reads and writes, also
// with SQPOLL, and vmsplice. Nothing is short or fails.
#include "uring.h"
#include "evict.h"
#include <signal.h>
#include <sys/wait.h>
#define P(x) ((uint64_t)(uintptr_t)(x))

static unsigned long value(size_t i) { return i * 0x9e3779b97f4a7c15ul; }

static void fill(void)
{
    for (size_t i = 0; i < AREA_SIZE / 8; i++)
        ((unsigned long *)AREA)[i] = value(i);
}

static int right(const unsigned long *p, size_t from, size_t bytes)
{
    for (size_t i = 0; i < bytes / 8; i++)
        if (p[i] != value(from / 8 + i))
            return 0;
    return 1;
}

static int transfers(unsigned flags)
{
    struct ring r;
    struct iovec v[3] = {{AREA, 5000}, {AREA + 5000, 11 << 20}, {AREA + 5000 + (11 << 20), AREA_SIZE - 5000 - (11 << 20)}};
    int wake = flags ? 3 : 1;
    ring_idle = 50;
    CHECK(!ring_open(&r, 8, flags, 0));
    fill();
    area_cold();
    int fd = open("/mnt/copy", O_CREAT | O_RDWR | O_TRUNC, 0600);
    CHECK(fd >= 0);
    push(&r, (struct sqe){.op = 23, .fd = fd, .addr = P(AREA), .len = AREA_SIZE});
    CHECK(syscall(426, r.fd, 1, 1, wake, NULL, 0) == 1 && pop(&r).res == (int)AREA_SIZE);
    CHECK(!close(fd));
    memset(AREA, 0, AREA_SIZE);
    area_cold();
    CHECK((fd = open("/mnt/copy", O_RDWR)) >= 0);
    push(&r, (struct sqe){.op = 1, .fd = fd, .addr = P(v), .len = 3});
    CHECK(syscall(426, r.fd, 1, 1, wake, NULL, 0) == 1 && pop(&r).res == (int)AREA_SIZE);
    CHECK(right((void *)AREA, 0, AREA_SIZE) && !close(fd));
    ring_close(&r);
    return 0;
}

static int spliced(void)
{
    int p[2], status;
    CHECK(!pipe(p));
    fill();
    area_cold();
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        static unsigned long in[8192];
        size_t done = 0, have = 0;
        close(p[1]);
        for (ssize_t n; (n = read(p[0], (char *)in + have, sizeof in - have)) > 0;)
            if ((have += n) == sizeof in) {
                if (!right(in, done, have))
                    _exit(1);
                done += have, have = 0;
            }
        _exit(done != AREA_SIZE);
    }
    CHECK(!close(p[0]));
    struct iovec v = {AREA, AREA_SIZE};
    CHECK(vmsplice(p[1], &v, 1, 0) == (ssize_t)AREA_SIZE && !close(p[1]));
    CHECK(waitpid(pid, &status, 0) == pid && !status);
    return 0;
}

// Locked pages take the whole cache (32 MiB in the test kernel), so that no
// page of the buffer can be loaded until their owner ends.
static int crowded(void)
{
    enum { LOCKED = 48 << 20 };
    struct ring r;
    int p[2], status;
    fill();
    area_cold();
    int fd = open("/mnt/copy", O_CREAT | O_RDWR | O_TRUNC, 0600), big = open("/mnt/pin", O_CREAT | O_RDWR, 0600);
    CHECK(fd >= 0 && big >= 0 && !pipe(p) && !ring_open(&r, 8, 0, 0));
    static char zeros[1 << 20];
    for (int i = 0; i < LOCKED >> 20; i++)
        CHECK(write(big, zeros, sizeof zeros) == sizeof zeros);
    CHECK(!fsync(big));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        size_t locked = 0;
        for (size_t step = 1 << 20; step >= PAGE; step /= 2)
            for (; locked + step <= LOCKED; locked += step) {
                char *m = mmap(NULL, step, PROT_READ, MAP_SHARED, big, locked);
                if (m == MAP_FAILED || mlock(m, step)) {
                    munmap(m, step);
                    break;
                }
            }
        printf("locked %zu pages\n", locked / PAGE);
        if (write(p[1], "x", 1) != 1)
            _exit(1);
        usleep(300000);
        _exit(0);
    }
    char c;
    CHECK(read(p[0], &c, 1) == 1);
    int res = one(&r, (struct sqe){.op = 23, .fd = fd, .addr = P(AREA), .len = 4 << 20});
    printf("write from cold pages while crowded: %d\n", res);
    CHECK(res == 4 << 20);
    CHECK(waitpid(pid, &status, 0) == pid && !status);
    CHECK(right((void *)AREA, 0, 4 << 20));
    ring_close(&r);
    close(fd); close(big); close(p[0]); close(p[1]);
    return unlink("/mnt/pin");
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    CHECK(!mkdir("/mnt", 0755));
    area_map();
    CHECK(!transfers(0) && !transfers(2));
    CHECK(!spliced() && !crowded());
    CHECK(!unlink("/mnt/copy"));
    area_unmap();
    CHECK(!rmdir("/mnt"));
    return 0;
}
