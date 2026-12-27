// Microbenchmarks behind make bench-build: "procbench DIR" times the kernel
// paths a configure script leans on. Prints one MICRO line per operation.
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static char path[256], buf[4096];
static const char *dir;
static int ab[2], ba[2];

static void check(int ok, const char *what)
{
    if (!ok) {
        perror(what);
        exit(1);
    }
}

static void reap(pid_t pid)
{
    int status;
    check(pid > 0 && waitpid(pid, &status, 0) == pid && !status, "child");
}

static void do_fork(void)
{
    pid_t pid = fork();
    if (!pid)
        _exit(0);
    reap(pid);
}

static void do_exec(void)
{
    pid_t pid = fork();
    if (!pid) {
        execl("/bin/busybox", "true", (char *)0);
        _exit(1);
    }
    reap(pid);
}

static void do_shell(void)
{
    pid_t pid = fork();
    if (!pid) {
        execl("/bin/sh", "sh", "-c", "x=`echo a | sed s/a/b/`; test $x = b", (char *)0);
        _exit(1);
    }
    reap(pid);
}

static void do_pipe(void)
{
    check(write(ab[1], buf, 1) == 1 && read(ba[0], buf, 1) == 1, "pipe");
}

static void do_stat(void)
{
    struct stat st;
    check(!stat("/usr/include/bits/alltypes.h", &st), "stat");
}

static void do_miss(void)
{
    struct stat st;
    check(stat("/usr/include/bits/missing.h", &st) < 0, "miss");
}

static void do_read(void)
{
    int fd = open("/usr/include/stdio.h", O_RDONLY);
    check(fd >= 0 && read(fd, buf, sizeof buf) > 0, "read");
    close(fd);
}

static void do_create(void)
{
    snprintf(path, sizeof path, "%s/conftest.c", dir);
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
    check(fd >= 0 && write(fd, buf, 600) == 600, "create");
    close(fd);
    check(!unlink(path), "unlink");
}

static void do_fault(void)
{
    char *p = mmap(0, 64 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(p != MAP_FAILED, "mmap");
    for (int i = 0; i < 64; i++)
        p[i * 4096] = 1;
    munmap(p, 64 * 4096);
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

static void bench(const char *name, void (*f)(void), int n)
{
    f();
    double start = now();
    for (int i = 0; i < n; i++)
        f();
    printf("MICRO %s us=%.1f\n", name, (now() - start) / n);
    fflush(stdout);
}

int main(int argc, char **argv)
{
    dir = argc > 1 ? argv[1] : "/tmp";
    bench("fork-exit", do_fork, 300);
    bench("fork-exec", do_exec, 300);
    bench("shell-pipeline", do_shell, 100);
    check(!pipe(ab) && !pipe(ba), "pipe");
    pid_t echo = fork();
    if (!echo) {
        close(ab[1]);
        while (read(ab[0], buf, 1) == 1)
            check(write(ba[1], buf, 1) == 1, "echo");
        _exit(0);
    }
    bench("pipe-roundtrip", do_pipe, 3000);
    close(ab[1]);
    reap(echo);
    bench("stat", do_stat, 5000);
    bench("stat-missing", do_miss, 5000);
    bench("open-read-close", do_read, 5000);
    bench("create-unlink", do_create, 1000);
    bench("fault-64-pages", do_fault, 200);
}
