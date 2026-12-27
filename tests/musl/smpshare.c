// Calls that skip the kernel lock (kernel/fast.c) against calls that change
// the same files, descriptors, memory and tasks from other cores.
#include "smp.h"
#include <sys/resource.h>
#include <sys/stat.h>

#define RECORDS 20000
#define SIZE 65536
static int shared, data;
static atomic_int stop, records[RECORDS];
static char *volatile target;

static void name(char *out, int i) { sprintf(out, "/tmp/share/%d", i); }

// Reads through one description must hand out each record exactly once.
static void *consume(void *arg)
{
    int id;
    ssize_t n;
    struct iovec { void *base; size_t len; } v[2] = {{&id, 1}, {(char *)&id + 1, 3}};
    while ((n = arg ? syscall(SYS_readv, shared, v, 2) : read(shared, &id, 4)) == 4)
        records[id]++;
    assert(!n);
    return NULL;
}

// The file always holds one repeated byte, so a mixture is a torn read.
static void *read_whole(void *arg)
{
    char *buf = malloc(SIZE + 8), *p = buf + (long)arg;
    while (!stop) {
        ssize_t n = pread(data, p, SIZE, 0);
        assert(n >= 0 && n <= SIZE);
        for (ssize_t i = 1; i < n; i++)
            assert(p[i] == p[0]);
        struct stat st;
        assert(!fstat(data, &st) && (st.st_size == SIZE || st.st_size == 0));
    }
    free(buf);
    return NULL;
}

// One of the two names exists at any time, and what is found is a file of 7.
static void *look(void *arg)
{
    struct stat st;
    while (!stop) {
        int found = 0;
        for (int i = 0; i < 2; i++) {
            char path[32];
            name(path, i);
            int err = stat(path, &st);
            assert(!err || errno == ENOENT);
            assert(err || (S_ISREG(st.st_mode) && st.st_size == 7));
            found += !err;
        }
        assert(syscall(SYS_getpid) == getpid() && getuid() == 0);
        assert(access("/tmp/share/none", F_OK) == -1 && errno == ENOENT);
        (void)found;
    }
    return arg;
}

// The buffer of these reads comes and goes, and turns read-only.
static void *read_into(void *arg)
{
    while (!stop) {
        ssize_t n = pread(data, target, 4096, 0);
        assert(n == 4096 || n == 0 || (n == -1 && errno == EFAULT));
        struct timespec ts;
        assert(!syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &ts) && ts.tv_nsec < 1000000000);
        int err = syscall(SYS_clock_gettime, CLOCK_REALTIME, target);
        assert(!err || errno == EFAULT);
    }
    return arg;
}

static void *change(void *arg)
{
    static char block[SIZE];
    char a[32], b[32];
    for (int i = 0; i < 1500; i++) {
        name(a, i & 1);
        name(b, ~i & 1);
        assert(!rename(a, b));
        memset(block, 'a' + i % 26, SIZE);
        if (i % 16 == 0)
            assert(!ftruncate(data, 0));
        assert(pwrite(data, block, SIZE, 0) == SIZE);
        int prot = i % 3 == 0 ? PROT_READ : PROT_READ | PROT_WRITE;
        assert(!mprotect(target, 4096, prot));
        if (i % 3 == 1)
            assert(mmap(target, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == target);
        if (i % 50 == 0) {
            pid_t pid = fork(); // makes every page copy-on-write
            if (!pid)
                _exit(0);
            assert(waitpid(pid, NULL, 0) == pid);
        }
    }
    stop = 1;
    return arg;
}

// A bare loop of quick calls still takes signals and is charged for.
static void killed(void)
{
    pid_t pid = fork();
    if (!pid)
        for (;;)
            syscall(SYS_getppid);
    usleep(300000);
    assert(!kill(pid, SIGTERM));
    int status;
    struct rusage u;
    assert(wait4(pid, &status, 0, &u) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
    long user = u.ru_utime.tv_sec * 1000000 + u.ru_utime.tv_usec, sys = u.ru_stime.tv_sec * 1000000 + u.ru_stime.tv_usec;
    printf("killed after user=%ld sys=%ld us\n", user, sys);
    assert(sys > 0 && user + sys > 50000);
}

static void pipes(void)
{
    int p[2];
    char out[5000], in[9000];
    assert(!pipe2(p, O_NONBLOCK));
    for (int i = 0; i < 300; i++) {
        memset(out, i, sizeof out);
        assert(write(p[1], out, sizeof out) == sizeof out);
        assert(write(p[1], out, 77) == 77);
        assert(read(p[0], in, sizeof in) == 5077 && in[0] == (char)i && in[5076] == (char)i);
        assert(read(p[0], in, 1) == -1 && errno == EAGAIN);
    }
}

// More processes than CPUs. Half of them keep the kernel lock busy, so the
// calls of the others have to wait for their share. Results must be theirs, and
// registers and the stack must survive.
static void contended(void)
{
    int n = 2 * cpus() + 2, fd = open("/tmp/share/busy", O_RDWR | O_CREAT, 0600);
    static unsigned char all[SIZE];
    for (int i = 0; i < SIZE; i++)
        all[i] = i * 7 ^ i >> 8;
    assert(write(fd, all, SIZE) == SIZE && !close(fd));
    for (int i = 0; i < n; i++) {
        pid_t pid = fork();
        assert(pid >= 0);
        if (pid)
            continue;
        double end = now() + 1.5;
        if (i & 1) {
            // With gaps, or nobody else ever gets a share after the first try.
            for (unsigned j = 0; now() < end; j++) {
                assert(syscall(SYS_umask, 022) >= 0);
                for (volatile unsigned k = 0; k < j % 64 * 32; k++) {}
            }
            _exit(0);
        }
        fd = open("/tmp/share/busy", O_RDONLY);
        assert(fd >= 0);
        for (int j = 1; now() < end; j++) {
            unsigned char buf[600];
            int len = 1 + j * 31 % 599, at = j * 97 % (SIZE - 600);
            struct stat st;
            assert(lseek(fd, at, SEEK_SET) == at && read(fd, buf, len) == len && !memcmp(buf, all + at, len));
            assert(pread(fd, buf, len, 0) == len && !memcmp(buf, all, len) && lseek(fd, 0, SEEK_CUR) == at + len);
            assert(!fstat(fd, &st) && st.st_size == SIZE && fcntl(fd, F_GETFD) == 0);
            assert(stat("/tmp/share/nobody", &st) == -1 && errno == ENOENT);
        }
        _exit(0);
    }
    for (int i = 0, status; i < n; i++)
        assert(wait(&status) > 0 && !status);
    assert(!unlink("/tmp/share/busy"));
    puts("contended ok");
}

int main(void)
{
    setbuf(stdout, NULL);
    printf("cpus=%d\n", cpus());
    pipes();
    mkdir("/tmp", 0777);
    assert(!mkdir("/tmp/share", 0755));
    shared = open("/tmp/share/list", O_RDWR | O_CREAT, 0600);
    for (int i = 0; i < RECORDS; i++)
        assert(write(shared, &i, 4) == 4);
    assert(!lseek(shared, 0, SEEK_SET));
    contended();
    pthread_t t[8];
    for (long i = 0; i < 4; i++)
        t[i] = start(consume, i & 1);
    for (int i = 0; i < 4; i++)
        join(t[i]);
    for (int i = 0; i < RECORDS; i++)
        assert(records[i] == 1);
    puts("position ok");

    int fd = open("/tmp/share/0", O_WRONLY | O_CREAT, 0644);
    assert(write(fd, "content", 7) == 7 && !close(fd));
    data = open("/tmp/share/data", O_RDWR | O_CREAT, 0600);
    static char block[SIZE];
    assert(pwrite(data, block, SIZE, 0) == SIZE);
    target = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(target != MAP_FAILED);
    void *(*fn[])(void *) = {read_whole, read_whole, look, look, read_into, change};
    for (long i = 0; i < 6; i++)
        t[i] = start(fn[i], i * 3);
    for (int i = 0; i < 6; i++)
        join(t[i]);
    puts("changes ok");
    killed();
    char last[32];
    name(last, 0); // 1500 renames, an even number
    assert(!unlink(last) && !unlink("/tmp/share/data") && !unlink("/tmp/share/list") && !rmdir("/tmp/share"));
    puts("smpshare ok");
}
