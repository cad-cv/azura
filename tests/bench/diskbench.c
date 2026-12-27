// Guest side of make bench-disk. "run LABEL CMD..." times one command,
// "disk DIR" runs sequential, random and small-file phases, each printing a
// BENCH line with wall, CPU and /proc/diskstats deltas. "verify DIR" rereads.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define BIG (64u << 20)
#define CHUNK 65536u
#define FILES 2000

struct sample {
    double wall, user, sys;
    unsigned long d[17];
};

static void die(const char *what)
{
    printf("BENCHFAIL %s errno=%d\n", what, errno);
    exit(1);
}

static struct sample sample(void)
{
    struct sample s = {0};
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    s.wall = t.tv_sec * 1e3 + t.tv_nsec / 1e6;
    // All CPUs together. getrusage has no children here.
    FILE *p = fopen("/proc/stat", "r");
    double irq = 0, softirq = 0; // Linux counts these apart from sys.
    if (!p || fscanf(p, "cpu %lf %*u %lf %*u %*u %lf %lf", &s.user, &s.sys, &irq, &softirq) != 4)
        die("stat");
    fclose(p);
    s.user *= 10;
    s.sys = (s.sys + irq + softirq) * 10;
    FILE *f = fopen("/proc/diskstats", "r");
    char name[32];
    if (!f || fscanf(f, "%*u %*u %31s", name) != 1)
        die("diskstats");
    for (int i = 0; i < 17; i++)
        if (fscanf(f, "%lu", &s.d[i]) != 1)
            die("diskstats fields");
    fclose(f);
    return s;
}

static void report(const char *label, struct sample a)
{
    struct sample b = sample();
    for (int i = 0; i < 17; i++)
        b.d[i] -= a.d[i];
    printf("BENCH %s wall=%.0f user=%.0f sys=%.0f busy=%lu rd=%lu rdkb=%lu wr=%lu wrkb=%lu flush=%lu flushms=%lu\n",
           label, b.wall - a.wall, b.user - a.user, b.sys - a.sys, b.d[9], b.d[0], b.d[2] / 2,
           b.d[4], b.d[6] / 2, b.d[15], b.d[16]);
    fflush(stdout);
}

static unsigned char buf[CHUNK];

static void fill(unsigned seed, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        seed = seed * 1103515245 + 12345;
        buf[i] = seed >> 16;
    }
}

static int check(unsigned seed, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        seed = seed * 1103515245 + 12345;
        if (buf[i] != (unsigned char)(seed >> 16))
            return 0;
    }
    return 1;
}

static int openat_dir(const char *dir, const char *name, int flags)
{
    char path[256];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    int fd = open(path, flags, 0644);
    if (fd < 0)
        die(path);
    return fd;
}

static void small(const char *dir, int phase)
{
    char path[256];
    for (int i = 0; i < FILES; i++) {
        size_t n = 512 + i * 37 % 12000;
        snprintf(path, sizeof path, "%s/new/%d/%d", dir, i % 20, i);
        if (phase == 2) {
            if (unlink(path))
                die("unlink");
            continue;
        }
        int fd = open(path, phase ? O_RDONLY : O_CREAT | O_EXCL | O_WRONLY, 0644);
        if (fd < 0)
            die(path);
        if (!phase) {
            fill(i, n);
            if (write(fd, buf, n) != (ssize_t)n)
                die("small write");
        } else if (read(fd, buf, CHUNK) != (ssize_t)n || !check(i, n))
            die("small verify");
        close(fd);
    }
}

// Host-prepared files are cold on the first read of a boot.
static void disk(const char *dir)
{
    struct sample s = sample();
    int fd = openat_dir(dir, "big", O_RDWR);
    for (unsigned i = 0; i < BIG / CHUNK; i++)
        if (read(fd, buf, CHUNK) != CHUNK)
            die("seq read");
    report("seq-read-64M", s);

    unsigned r = 1;
    s = sample();
    for (int i = 0; i < 4000; i++) {
        r = r * 1103515245 + 12345;
        if (pread(fd, buf, 4096, (off_t)(r >> 8) % (BIG / 4096) * 4096) != 4096)
            die("rand read");
    }
    report("rand-read-4k", s);
    s = sample();
    for (int i = 0; i < 4000; i++) {
        r = r * 1103515245 + 12345;
        if (pwrite(fd, buf, 4096, (off_t)(r >> 8) % (BIG / 4096) * 4096) != 4096)
            die("rand write");
    }
    if (fsync(fd))
        die("fsync");
    report("rand-write-4k", s);
    close(fd);

    s = sample();
    fd = openat_dir(dir, "seq", O_CREAT | O_TRUNC | O_RDWR);
    for (unsigned i = 0; i < BIG / CHUNK; i++) {
        fill(i, CHUNK);
        if (write(fd, buf, CHUNK) != CHUNK)
            die("seq write");
    }
    if (fsync(fd))
        die("fsync");
    close(fd);
    report("seq-write-64M", s);

    char path[256];
    s = sample();
    for (int i = 0; i < FILES; i++) {
        snprintf(path, sizeof path, "%s/small/%d", dir, i);
        fd = open(path, O_RDONLY);
        if (fd < 0 || read(fd, buf, CHUNK) <= 0)
            die("small read");
        close(fd);
    }
    report("small-read", s);

    s = sample();
    snprintf(path, sizeof path, "%s/new", dir);
    if (mkdir(path, 0755))
        die("mkdir");
    for (int i = 0; i < 20; i++) {
        snprintf(path, sizeof path, "%s/new/%d", dir, i);
        if (mkdir(path, 0755))
            die("mkdir");
    }
    small(dir, 0);
    sync();
    report("small-create", s);
}

static void verify(const char *dir)
{
    int fd = openat_dir(dir, "seq", O_RDONLY);
    for (unsigned i = 0; i < BIG / CHUNK; i++)
        if (read(fd, buf, CHUNK) != CHUNK || !check(i, CHUNK))
            die("seq verify");
    close(fd);
    small(dir, 1);
    printf("VERIFIED %s\n", dir);
    struct sample s = sample();
    small(dir, 2);
    sync();
    report("small-delete", s);
}

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "disk"))
        disk(argv[2]);
    else if (argc == 3 && !strcmp(argv[1], "verify"))
        verify(argv[2]);
    else if (argc > 3 && !strcmp(argv[1], "run")) {
        struct sample s = sample();
        pid_t pid = fork();
        if (!pid) {
            execvp(argv[3], argv + 3);
            die("exec");
        }
        int status = 0;
        if (pid < 0 || waitpid(pid, &status, 0) != pid)
            die("wait");
        report(argv[2], s);
        return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
    } else
        return 2;
    return 0;
}
