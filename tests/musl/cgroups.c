// Control groups: the tree and its rules, pids, memory and cpu limits, freeze,
// kill, events, CLONE_INTO_CGROUP and a cgroup namespace.
#include "ns.h"
#include <poll.h>
#include <stdbool.h>
#include <sys/mman.h>
#include <sys/statfs.h>
#include <time.h>
#define R "/sys/fs/cgroup/"

static long value(const char *path, const char *key)
{
    char *s = slurp(path);
    CHECK(s);
    if (*key)
        CHECK((s = strstr(s, key)));
    return atol(s + strlen(key));
}
static double now(clockid_t clock)
{
    struct timespec ts;
    clock_gettime(clock, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}
static void enter(const char *group)
{
    char path[64];
    snprintf(path, sizeof path, R "%s/cgroup.procs", group);
    CHECK(!put(path, "0"));
}

static void tree(void)
{
    struct statfs fs;
    CHECK(!statfs(R, &fs) && fs.f_type == 0x63677270);
    CHECK(!strcmp(slurp(R "cgroup.controllers"), "cpu memory pids\n") && !strcmp(slurp("/proc/self/cgroup"), "0::/\n"));
    CHECK(!mkdir(R "a", 0755) && !strcmp(slurp(R "a/cgroup.controllers"), "\n") && access(R "a/pids.max", F_OK));
    CHECK(!put(R "cgroup.subtree_control", "+pids +memory +cpu") && !access(R "a/pids.max", F_OK));
    CHECK(!strcmp(slurp(R "a/pids.max"), "max\n") && !strcmp(slurp(R "a/cpu.max"), "max 100000\n"));
    CHECK(access(R "a/none", F_OK) && open(R "a/none", O_CREAT | O_WRONLY, 0644) < 0);
    CHECK(!mkdir(R "a/b", 0755));
    FAILS(rmdir(R "a"), EBUSY);
    FAILS(put(R "a/b/cgroup.subtree_control", "+pids"), ENOENT);
    CHECK(!put(R "a/cgroup.subtree_control", "+pids"));
    CHECK(!access(R "a/b/pids.max", F_OK) && access(R "a/b/memory.max", F_OK));
    FAILS(put(R "cgroup.subtree_control", "-pids"), EBUSY);
    FAILS(put(R "a/cgroup.procs", "0"), EBUSY); // inner groups hold no processes
    CHECK(!value(R "a/cgroup.events", "populated "));
    pid_t c = fork();
    if (!c) {
        enter("a/b");
        CHECK(!strcmp(slurp("/proc/self/cgroup"), "0::/a/b\n"));
        pause();
    }
    while (value(R "a/cgroup.events", "populated ") != 1)
        usleep(1000);
    CHECK(value(R "a/b/cgroup.procs", "") == c && value(R "a/pids.current", "") == 1);
    FAILS(rmdir(R "a/b"), EBUSY);
    CHECK(!put(R "a/cgroup.kill", "1") && finish(c) == 256 + SIGKILL && !value(R "a/cgroup.events", "populated "));
    CHECK(!rmdir(R "a/b") && !rmdir(R "a"));
}

static void tasks(void)
{
    CHECK(!mkdir(R "p", 0755) && !put(R "p/pids.max", "2"));
    CHILD(0, {
        enter("p");
        pid_t a = fork();
        if (!a)
            _exit(pause());
        CHECK(a > 0);
        FAILS(fork(), EAGAIN);
        CHECK(value(R "p/pids.current", "") == 2 && value(R "p/pids.events", "max ") == 1);
        CHECK(!kill(a, SIGKILL));
        finish(a);
        CHILD(0, _exit(0));
    });
    // Born inside.
    struct { unsigned long flags, pidfd, child, parent, exit_signal, stack, size, tls, set_tid, set_tid_size, cgroup; } a = {
        .flags = 0x200000000, .exit_signal = SIGCHLD};
    int fd = open(R "p", O_RDONLY | O_DIRECTORY);
    a.cgroup = fd;
    pid_t c = syscall(SYS_clone3, &a, sizeof a);
    CHECK(c >= 0);
    if (!c)
        _exit(strcmp(slurp("/proc/self/cgroup"), "0::/p\n") != 0);
    CHECK(!finish(c) && !strcmp(slurp("/proc/self/cgroup"), "0::/\n"));
    close(fd);
    CHECK(!rmdir(R "p"));
}

static void freeze(void)
{
    volatile long *n = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(!mkdir(R "f", 0755));
    pid_t c = fork();
    if (!c) {
        enter("f");
        for (;;)
            ++*n;
    }
    while (!*n)
        usleep(1000);
    CHECK(!put(R "f/cgroup.freeze", "1"));
    usleep(30000);
    long seen = *n;
    usleep(100000);
    CHECK(*n == seen && value(R "f/cgroup.events", "frozen ") == 1);
    CHECK(!put(R "f/cgroup.freeze", "0"));
    usleep(100000);
    CHECK(*n != seen && !put(R "f/cgroup.freeze", "1"));
    CHECK(!kill(c, SIGKILL) && finish(c) == 256 + SIGKILL && !rmdir(R "f")); // also while frozen
    munmap((void *)n, 4096);
}

static void memory(void)
{
    CHECK(!mkdir(R "m", 0755) && !put(R "m/memory.max", "16M") && value(R "m/memory.max", "") == 16 << 20);
    pid_t c = fork();
    if (!c) {
        enter("m");
        char *p = mmap(NULL, 64 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        memset(p, 1, 8 << 20);
        long used = value(R "m/memory.current", "");
        CHECK(used >= 8 << 20 && used < 12 << 20);
        memset(p, 1, 64 << 20);
        _exit(0);
    }
    CHECK(finish(c) == 256 + SIGKILL && value(R "m/memory.events", "oom_kill ") == 1);
    CHECK(!value(R "m/memory.current", "") && value(R "m/memory.peak", "") <= 17 << 20 && !rmdir(R "m"));
}

static void cpu(void)
{
    CHECK(!mkdir(R "c", 0755) && !put(R "c/cpu.max", "20000 100000") && !strcmp(slurp(R "c/cpu.max"), "20000 100000\n"));
    CHILD(0, {
        enter("c");
        double wall = now(CLOCK_MONOTONIC);
        while (now(CLOCK_MONOTONIC) < wall + 1) {
        }
        double used = now(CLOCK_PROCESS_CPUTIME_ID);
        if (used < 0.1 || used > 0.35)
            dprintf(2, "cpu %f\n", used);
        CHECK(used > 0.1 && used < 0.35);
    });
    CHECK(value(R "c/cpu.stat", "usage_usec ") > 100000 && value(R "c/cpu.stat", "nr_throttled ") > 3);
    CHECK(!put(R "c/cpu.max", "max") && !put(R "c/cpu.weight", "10"));
    FAILS(put(R "c/cpu.weight", "0"), ERANGE);
    cpu_set_t one;
    CPU_ZERO(&one);
    CPU_SET(0, &one);
    pid_t c[2];
    int gate[2];
    double *used = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(!pipe(gate));
    for (int i = 0; i < 2; i++)
        if (!(c[i] = fork())) {
            char b;
            close(gate[1]);
            if (i)
                enter("c");
            CHECK(!sched_setaffinity(0, sizeof one, &one) && !read(gate[0], &b, 1));
            for (double end = now(CLOCK_MONOTONIC) + 1; now(CLOCK_MONOTONIC) < end;) {
            }
            used[i] = now(CLOCK_PROCESS_CPUTIME_ID);
            _exit(0);
        }
    usleep(50000);
    close(gate[0]);
    close(gate[1]);
    CHECK(!finish(c[0]) && !finish(c[1]) && used[0] > 3 * used[1]);
    munmap(used, 4096);
    CHECK(!rmdir(R "c"));
}

static void apart(void)
{
    CHECK(!mkdir(R "n", 0755) && !mkdir("/tmp/cg", 0755));
    CHILD(0, {
        enter("n");
        CHECK(!unshare(CLONE_NEWCGROUP | CLONE_NEWNS) && !strcmp(slurp("/proc/self/cgroup"), "0::/\n"));
        CHECK(!mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) && !mount("cg", "/tmp/cg", "cgroup2", 0, NULL));
        CHECK(!access("/tmp/cg/cgroup.type", F_OK) && access("/tmp/cg/n", F_OK) && value("/tmp/cg/cgroup.procs", "") == getpid());
        CHECK(!mkdir("/tmp/cg/leaf", 0755) && !put("/tmp/cg/leaf/cgroup.procs", "0"));
        CHECK(!strcmp(slurp("/proc/self/cgroup"), "0::/leaf\n") && !put(R "cgroup.procs", "0"));
        CHECK(!strcmp(slurp("/proc/self/cgroup"), "0::/..\n") && !rmdir("/tmp/cg/leaf"));
    });
    CHECK(!rmdir(R "n") && !rmdir("/tmp/cg"));
}

int main(void)
{
    long before = syscall(10005);
    bool own = access(R "cgroup.procs", F_OK); // no /sys in the test image
    if (own)
        CHECK(!mkdir("/sys", 0755) && !mount("sysfs", "/sys", "sysfs", 0, NULL));
    if (own)
        CHECK(!mount("cgroup2", R, "cgroup2", 0, NULL));
    long heap = syscall(10005);
    tree();
    tasks();
    freeze();
    memory();
    cpu();
    apart();
    CHECK(!put(R "cgroup.subtree_control", "-pids -memory -cpu"));
    CHECK(syscall(10005) - heap < 4096);
    if (own)
        CHECK(!umount(R) && !umount("/sys") && !rmdir("/sys") && syscall(10005) - before < 4096);
    puts("cgroups ok");
}
