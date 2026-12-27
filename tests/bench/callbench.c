// Single-process latencies for make bench-linux: "callbench DIR" times system
// calls, files, directories, memory and process creation. Prints MICRO lines,
// see bench.h. The user-* lines run no kernel code and check the emulator.
#include "bench.h"
#include <dirent.h>
#include <ftw.h>
#include <poll.h>
#include <spawn.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/resource.h>

#define PAGES 64
#define WATCHED 900

static _Alignas(16) char buf[65536], other[65536 + 16];
static char path[256];
static int fd, epoll, watched[WATCHED], turn;
static struct pollfd polled[WATCHED];
static volatile unsigned long sink;
static void *big, *page;
extern char **environ;

static void user_int(void)
{
    unsigned long x = sink;
    for (int i = 0; i < 10000; i++)
        x = x * 6364136223846793005ul + 1;
    sink = x;
}
static void user_copy(void)
{
    memcpy(other, buf, sizeof buf);
    asm volatile("" : : "r"(other) : "memory");
}
static void null_call(void) { syscall(SYS_getppid); }
static void gettime(void) { now(); }
static void yield(void) { sched_yield(); }
static void read_1(void) { check(pread(fd, buf, 1, 0) == 1, "read"); }
static void read_64k(void) { check(pread(fd, buf, 65536, 0) == 65536, "read"); }
static void write_1(void) { check(pwrite(fd, buf, 1, 0) == 1, "write"); }
static void write_64k(void) { check(pwrite(fd, buf, 65536, 0) == 65536, "write"); }
static void read_odd(void) { check(pread(fd, other + 4, 65536, 0) == 65536, "read"); }
static void write_odd(void) { check(pwrite(fd, other + 4, 65536, 0) == 65536, "write"); }
static void do_fstat(void)
{
    struct stat st;
    check(!fstat(fd, &st), "fstat");
}
static void do_stat(void)
{
    struct stat st;
    check(!stat("/usr/include/bits/alltypes.h", &st), "stat");
}
static void open_close(void)
{
    int f = open("/usr/include/stdio.h", O_RDONLY);
    check(f >= 0 && !close(f), "open");
}
static void create_unlink(void)
{
    int f = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
    check(f >= 0 && !close(f) && !unlink(path), "create");
}
static void create_4k(void)
{
    int f = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
    check(f >= 0 && write(f, buf, 4096) == 4096 && !close(f) && !unlink(path), "create 4k");
}

static void read_dir(void)
{
    DIR *d = opendir("many");
    int n = 0;
    check(d != 0, "opendir");
    while (readdir(d))
        n++;
    closedir(d);
    check(n == 1002, "readdir");
}
static int visit(const char *name, const struct stat *st, int type, struct FTW *ftw)
{
    (void)name, (void)type, (void)ftw;
    sink += st->st_size;
    return 0;
}
static void walk(void) { check(!nftw("/usr/include", visit, 20, FTW_PHYS), "walk"); }

static void *map(size_t n, int file)
{
    void *p = mmap(0, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | (file < 0 ? MAP_ANONYMOUS : 0), file, 0);
    check(p != MAP_FAILED, "mmap");
    return p;
}
static void touch(int file, int pages, int write)
{
    volatile char *p = map(pages * 4096ul, file);
    for (int i = 0; i < pages; i++)
        if (write)
            p[i * 4096ul] = 1;
        else
            sink += p[i * 4096ul];
    munmap((void *)p, pages * 4096ul);
}
static void map_only(void) { munmap(map(PAGES * 4096, -1), PAGES * 4096); }
static void fault_anon(void) { touch(-1, PAGES, 1); }
static void fault_16m(void) { touch(-1, 4096, 1); }
static void fault_file(void) { touch(fd, PAGES, 0); }
static void fault_cow(void) { touch(fd, PAGES, 1); }
static void protect(void)
{
    static int on;
    if (on & 1)
        *(volatile char *)page = 1; // It is in use, so it must leave the TLB.
    check(!mprotect(page, 4096, on++ & 1 ? PROT_READ : PROT_READ | PROT_WRITE), "mprotect");
}

static void do_fork(void)
{
    pid_t pid = fork();
    if (!pid)
        _exit(0);
    reap(pid);
}
static void start(char **argv)
{
    pid_t pid;
    posix_spawn_file_actions_t a;
    posix_spawn_file_actions_init(&a);
    posix_spawn_file_actions_addopen(&a, 1, "/dev/null", O_WRONLY, 0);
    check(!posix_spawn(&pid, argv[0], &a, 0, argv, environ), argv[0]);
    posix_spawn_file_actions_destroy(&a);
    reap(pid);
}
static void fork_exec(void)
{
    pid_t pid = fork();
    if (!pid) {
        execl("/bin/busybox", "true", (char *)0);
        _exit(1);
    }
    reap(pid);
}
static void spawn_static(void) { start((char *[]){"/bin/busybox", "true", 0}); }
static void spawn_dynamic(void) { start((char *[]){"/usr/bin/make", "--version", 0}); }

static void handler(int sig) { sink += sig; }
static void self_signal(void) { kill(getpid(), SIGUSR1); }

static void epoll_ready(void)
{
    unsigned long one = 1;
    struct epoll_event e;
    int f = watched[turn++ % WATCHED];
    check(write(f, &one, 8) == 8 && epoll_wait(epoll, &e, 1, -1) == 1 && read(e.data.fd, &one, 8) == 8, "epoll");
}
static void epoll_change(void)
{
    struct epoll_event e = {.events = EPOLLIN, .data.fd = watched[7]};
    check(!epoll_ctl(epoll, EPOLL_CTL_MOD, watched[7], &e), "epoll_ctl");
}
static void poll_all(void) { check(poll(polled, WATCHED, 0) == 0, "poll"); }

static void nap(long ns)
{
    struct timespec t = {0, ns};
    nanosleep(&t, 0);
}
static void sleep_100us(void) { nap(100000); }
static void sleep_1ms(void) { nap(1000000); }

static void watch(void)
{
    struct rlimit r = {1024, 1024};
    setrlimit(RLIMIT_NOFILE, &r);
    epoll = epoll_create1(0);
    for (int i = 0; i < WATCHED; i++) {
        struct epoll_event e = {.events = EPOLLIN};
        e.data.fd = watched[i] = eventfd(0, 0);
        polled[i] = (struct pollfd){.fd = watched[i], .events = POLLIN};
        check(watched[i] >= 0 && !epoll_ctl(epoll, EPOLL_CTL_ADD, watched[i], &e), "watch");
    }
}

static void files(const char *dir)
{
    check(!mkdir(dir, 0755) || errno == EEXIST, "dir");
    check(!chdir(dir), "chdir");
    if (!mkdir("many", 0755))
        for (int i = 0; i < 1000; i++) {
            snprintf(path, sizeof path, "many/file-number-%d", i);
            close(open(path, O_CREAT | O_WRONLY, 0644));
        }
    snprintf(path, sizeof path, "%s/new-file.c", dir);
    fd = open("data", O_CREAT | O_RDWR, 0644);
    check(fd >= 0, "data");
    for (int i = 0; i < 16; i++)
        check(write(fd, buf, sizeof buf) == sizeof buf, "fill");
}

int main(int argc, char **argv)
{
    memset(buf, 1, sizeof buf);
    files(argc > 1 ? argv[1] : "/tmp");
    signal(SIGUSR1, handler);
    page = map(4096, -1);
    run("user-10k-multiply", user_int, 1);
    run("user-copy-64k", user_copy, 1);
    run("null-syscall", null_call, 1);
    run("clock-gettime", gettime, 1);
    run("sched-yield", yield, 1);
    run("signal-self", self_signal, 1);
    run("read-1", read_1, 1);
    run("write-1", write_1, 1);
    run("read-64k", read_64k, 1);
    run("write-64k", write_64k, 1);
    run("read-64k-unaligned", read_odd, 1);
    run("write-64k-unaligned", write_odd, 1);
    run("fstat", do_fstat, 1);
    run("stat", do_stat, 1);
    run("open-close", open_close, 1);
    run("create-unlink", create_unlink, 1);
    run("create-write-4k-unlink", create_4k, 1);
    run("readdir-1000", read_dir, 1);
    run("walk-usr-include", walk, 1);
    run("mmap-munmap", map_only, 1);
    run("mprotect-page", protect, 1);
    run("fault-anon-page", fault_anon, PAGES);
    run("fault-anon-page-of-16M", fault_16m, 4096);
    run("fault-file-page", fault_file, PAGES);
    run("fault-file-cow-page", fault_cow, PAGES);
    run("fork-exit", do_fork, 1);
    run("fork-exec-static", fork_exec, 1);
    run("spawn-static", spawn_static, 1);
    run("spawn-dynamic", spawn_dynamic, 1);
    big = map(64ul << 20, -1);
    memset(big, 1, 64ul << 20);
    run("fork-exit-64M", do_fork, 1);
    munmap(big, 64ul << 20);
    run("sleep-100us", sleep_100us, 1);
    run("sleep-1ms", sleep_1ms, 1);
    watch();
    run("epoll-1-of-900", epoll_ready, 1);
    run("epoll-ctl-mod", epoll_change, 1);
    run("poll-900", poll_all, 1);
    return 0;
}
