// userfaultfd: a handler thread fills missing pages and lifts write protection
// for user code and for system calls. Also errors, SIGBUS mode, fork and exit.
#include "swap.h"
#include <poll.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/ioctl.h>

#define N 64UL
#define CLOSED 0x80000
#define API _IOWR(0xaa, 0x3f, struct api)
#define REGISTER _IOWR(0xaa, 0, struct reg)
#define UNREGISTER _IOR(0xaa, 1, struct range)
#define WAKE _IOR(0xaa, 2, struct range)
#define COPY _IOWR(0xaa, 3, struct copy)
#define ZEROPAGE _IOWR(0xaa, 4, struct zero)
#define PROTECT _IOWR(0xaa, 6, struct guard)

struct api { uint64_t api, features, ioctls; };
struct range { uint64_t start, len; };
struct reg { struct range at; uint64_t mode, ioctls; };
struct copy { uint64_t dst, src, len, mode; int64_t done; };
struct zero { struct range at; uint64_t mode; int64_t done; };
struct guard { struct range at; uint64_t mode; };
struct message { uint8_t event, pad[7]; uint64_t flags, address, tid; };

static int fd;
static char *area;
static volatile int missing, guarded;

static int uffd(int flags, uint64_t features)
{
    int u = (int)syscall(282, flags);
    struct api a = {0xaa, features, 0};
    assert(u >= 0 && !ioctl(u, API, &a) && (a.ioctls & 3) == 3 && (a.features & 1));
    return u;
}

static int watch(int u, char *p, size_t pages, int mode)
{
    struct reg r = {{(uintptr_t)p, pages * PAGE}, mode, 0};
    int err = ioctl(u, REGISTER, &r);
    assert(err || (r.ioctls & (1 << 3)));
    return err;
}

static int copy(int u, char *dst, size_t pages, int mode, int64_t *done)
{
    static char many[8 * PAGE] __attribute__((aligned(4096)));
    assert(pages <= 8);
    for (size_t i = 0; i < pages; i++)
        memset(many + i * PAGE, 'a' + (int)((dst - area) / PAGE + i) % 26, PAGE);
    struct copy c = {(uintptr_t)dst, (uintptr_t)many, pages * PAGE, mode, 0};
    int err = ioctl(u, COPY, &c);
    if (done)
        *done = c.done;
    return err;
}

static int guard(int u, char *p, size_t pages, int on)
{
    struct guard g = {{(uintptr_t)p, pages * PAGE}, on};
    return ioctl(u, PROTECT, &g);
}

static void *handler(void *arg)
{
    (void)arg;
    for (;;) {
        struct pollfd p = {fd, POLLIN, 0};
        struct message m;
        assert(poll(&p, 1, -1) == 1 && p.revents == POLLIN);
        long n = read(fd, &m, sizeof m);
        if (n < 0 && errno == EAGAIN)
            continue;
        assert(n == sizeof m && m.event == 0x12 && !(m.address % PAGE));
        char *at = (char *)m.address;
        if (at == area + (N - 1) * PAGE) {
            assert(!copy(fd, at, 1, 0, NULL));
            return NULL;
        }
        if (m.flags & 2) {
            assert(m.flags == 3);
            guarded++;
            assert(!guard(fd, at, 1, 0));
        } else {
            missing++;
            assert(!copy(fd, at, 1, 0, NULL));
        }
    }
}

static char letter(size_t page) { return (char)('a' + page % 26); }

static void serve(char *p, int shared)
{
    area = p;
    missing = guarded = 0;
    fd = uffd(CLOSED | O_NONBLOCK, 0);
    assert(!watch(fd, p, N, 3));
    pthread_t t;
    assert(!pthread_create(&t, NULL, handler, NULL));
    for (size_t i = 0; i < 16; i++)
        assert(p[i * PAGE + 7] == letter(i));
    assert(missing == 16);
    p[16 * PAGE] = 'X'; // a store sees the rest of the page
    assert(p[16 * PAGE + 1] == letter(16) && missing == 17 && !guarded);

    // System calls fault in the same way.
    int file = open("/uffd", O_RDWR | O_CREAT, 0600);
    assert(file >= 0 && write(file, p + 20 * PAGE, 3 * PAGE) == 3 * (long)PAGE && missing == 20);
    assert(pread(file, p + 24 * PAGE + 100, PAGE, 0) == (long)PAGE && missing == 22);
    assert(p[24 * PAGE + 99] == letter(24) && p[24 * PAGE + 100] == letter(20) && p[25 * PAGE + 100] == letter(25));

    assert(!guard(fd, p, 26, 1));
    assert(p[3 * PAGE] == letter(3) && !guarded);
    p[3 * PAGE] = 'Y';
    assert(guarded == 1 && p[3 * PAGE] == 'Y' && p[3 * PAGE + 1] == letter(3));
    p[3 * PAGE] = 'Z';
    assert(guarded == 1);
    assert(pread(file, p + 4 * PAGE, 2 * PAGE, 0) == 2 * (long)PAGE && guarded == 3 && p[5 * PAGE] == letter(21));
    assert(!mprotect(p, 2 * PAGE, PROT_READ) && !mprotect(p, 2 * PAGE, RW));
    p[PAGE] = 'W';
    assert(guarded == 4); // mprotect keeps the protection
    assert(!close(file) && !unlink("/uffd"));

    assert(!madvise(p, PAGE, MADV_DONTNEED) && p[0] == letter(0) && missing == (shared ? 22 : 23)); // the file still has it
    assert(p[(N - 1) * PAGE] == letter(N - 1) && !pthread_join(t, NULL));
}

static void errors(void)
{
    char *p = area;
    int64_t done;
    struct message m;
    assert(read(fd, &m, sizeof m) == -1 && errno == EAGAIN);
    assert(copy(fd, p, 1, 0, &done) == -1 && errno == EEXIST && done == -EEXIST);
    assert(copy(fd, p + 38 * PAGE, 1, 0, &done) == 0 && done == (long)PAGE);
    assert(copy(fd, p + 36 * PAGE, 4, 0, &done) == -1 && errno == EAGAIN && done == 2 * (long)PAGE);
    assert(copy(fd, p + 1, 1, 0, NULL) == -1 && errno == EINVAL);
    assert(copy(fd, p + N * PAGE, 1, 0, NULL) == -1 && errno == ENOENT);
    assert(guard(fd, p + N * PAGE, 1, 1) == -1 && errno == ENOENT);
    struct zero z = {{(uintptr_t)p + 40 * PAGE, 2 * PAGE}, 0, 0};
    int kind = ioctl(fd, ZEROPAGE, &z);
    assert(kind ? errno == EINVAL : z.done == 2 * (long)PAGE && !p[41 * PAGE]);
    struct range r = {(uintptr_t)p + 50 * PAGE, 2 * PAGE};
    assert(!ioctl(fd, UNREGISTER, &r) && !p[50 * PAGE] && !ioctl(fd, WAKE, &r));
    int other = uffd(CLOSED | O_NONBLOCK, 0);
    assert(watch(other, p, 1, 1) == -1 && errno == EBUSY && !close(other));
    int raw = (int)syscall(282, CLOSED);
    struct api a = {0xab, 0, 0};
    assert(raw >= 0 && ioctl(raw, REGISTER, &a) == -1 && errno == EINVAL);
    assert(ioctl(raw, API, &a) == -1 && errno == EINVAL && !close(raw));
    assert(syscall(282, 2) == -1 && errno == EINVAL);
}

static sigjmp_buf back;
static void on_bus(int sig) { (void)sig; siglongjmp(back, 1); }

static void bus(void)
{
    char *p = map(4);
    int u = uffd(CLOSED | O_NONBLOCK, 1 << 7);
    assert(!watch(u, p, 4, 1) && signal(SIGBUS, on_bus) != SIG_ERR);
    if (!sigsetjmp(back, 1)) {
        *(volatile char *)p = 1;
        assert(!"no signal");
    }
    int zero = open("/etc/passwd", O_RDONLY);
    if (zero >= 0) {
        assert(read(zero, p, 1) == -1 && errno == EFAULT);
        close(zero);
    }
    assert(!close(u) && !*p); // an ordinary region again
    signal(SIGBUS, SIG_DFL);
    assert(!munmap(p, 4 * PAGE));
}

static void *toucher(void *p)
{
    assert(!*(volatile char *)p);
    return NULL;
}

// A child is not watched, a waiting task can be killed, close lets go.
static void ends(void)
{
    char *p = map(4);
    int status, u = uffd(CLOSED | O_NONBLOCK, 0);
    assert(!watch(u, p, 4, 1));
    int pid = fork();
    assert(pid >= 0);
    if (!pid)
        _exit(p[0]);
    assert(waitpid(pid, &status, 0) == pid && !status);
    pid = fork();
    assert(pid >= 0);
    if (!pid) {
        int mine = uffd(CLOSED | O_NONBLOCK, 0);
        char *q = map(1);
        assert(!watch(mine, q, 1, 1));
        _exit(*q);
    }
    usleep(100000);
    assert(!waitpid(pid, &status, WNOHANG) && !kill(pid, SIGKILL));
    assert(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status));
    pthread_t t;
    assert(!pthread_create(&t, NULL, toucher, p));
    struct pollfd w = {u, POLLIN, 0};
    assert(poll(&w, 1, -1) == 1);
    assert(!close(u) && !pthread_join(t, NULL) && !munmap(p, 4 * PAGE));
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    char *p = map(N + 1);
    serve(p, 0);
    errors();
    assert(!close(fd) && !p[60 * PAGE] && !munmap(p, (N + 1) * PAGE));
    int m = open("/shared", O_RDWR | O_CREAT, 0600);
    assert(m >= 0 && !ftruncate(m, (N + 1) * PAGE));
    p = mmap(NULL, (N + 1) * PAGE, RW, MAP_SHARED, m, 0);
    assert(p != MAP_FAILED);
    serve(p, 1);
    char c;
    assert(pread(m, &c, 1, 3 * PAGE) == 1 && c == 'Z' && pread(m, &c, 1, 30 * PAGE) == 1 && !c);
    errors();
    assert(!close(fd) && !close(m) && !unlink("/shared") && !munmap(p, (N + 1) * PAGE));
    bus();
    ends();
    puts("uffd ok");
    return 0;
}
