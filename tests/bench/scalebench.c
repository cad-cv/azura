// "scalebench DIR" runs each operation on 1, 2, 4 and 8 cores at once, one pinned
// process per core, and prints operations per second of all processes as SCALE
// lines (median of 5 rounds of 300 ms). user runs no kernel code. PROCS=n runs
// only that many processes, SPIN=seconds makes it one long round for a profiler.
#include "bench.h"

#define ROUNDS 5
#define MOST 8 // processes
#define LENGTH 300000 // us

struct shared {
    int ready, go, stop;
    long done[MOST];
} *shared;

// Copies between buffers that differ modulo 8 take another path.
static _Alignas(16) char buf[65536 + 16];
static char path[256];
static const char *dir;
static int file, ab[2], ba[2], self;
static pid_t helper;
static volatile unsigned long sink;

static void user(void)
{
    unsigned long x = sink;
    for (int i = 0; i < 10000; i++)
        x = x * 6364136223846793005ul + 1;
    sink = x;
}
static void null_call(void) { syscall(SYS_getppid); }

// The echo process shares its partner's core.
static void pipe_start(void)
{
    check(!pipe(ab) && !pipe(ba), "pipe");
    helper = fork();
    if (helper)
        return;
    close(ab[1]);
    while (read(ab[0], buf, 1) == 1)
        check(write(ba[1], buf, 1) == 1, "echo");
    _exit(0);
}
static void pipe_trip(void) { check(write(ab[1], buf, 1) == 1 && read(ba[0], buf, 1) == 1, "pipe"); }
static void pipe_end(void)
{
    close(ab[1]);
    reap(helper);
}

static void read_start(void)
{
    snprintf(path, sizeof path, "%s/scale-%d", dir, self);
    file = open(path, O_CREAT | O_RDWR, 0644);
    check(file >= 0 && write(file, buf, 65536) == 65536, "file");
}
static void read_4k(void) { check(pread(file, buf, 4096, 8192) == 4096, "read"); }
static void read_64k(void) { check(pread(file, buf, 65536, 0) == 65536, "read"); }

static void read_odd(void) { check(pread(file, buf + 4, 65536, 0) == 65536, "read"); }

static void fault(void)
{
    volatile char *p = mmap(0, 64 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(p != MAP_FAILED, "mmap");
    for (int i = 0; i < 64; i++)
        p[i * 4096] = 1;
    munmap((void *)p, 64 * 4096);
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

static void create_start(void)
{
    snprintf(path, sizeof path, "%s/dir-%d", dir, self);
    check(!mkdir(path, 0755) || errno == EEXIST, "mkdir");
    snprintf(path, sizeof path, "%s/dir-%d/file", dir, self);
}
static void create(void)
{
    int f = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
    check(f >= 0 && write(f, buf, 600) == 600 && !close(f) && !unlink(path), "create");
}
static void do_stat(void)
{
    struct stat st;
    check(!stat("/usr/include/stdio.h", &st), "stat");
}

static const struct op {
    const char *name;
    void (*start)(void), (*f)(void), (*end)(void);
} ops[] = {
    {"user", 0, user, 0},
    {"null-syscall", 0, null_call, 0},
    {"pipe-roundtrip", pipe_start, pipe_trip, pipe_end},
    {"stat", 0, do_stat, 0},
    {"read-4k", read_start, read_4k, 0},
    {"read-64k", read_start, read_64k, 0},
    {"read-64k-unaligned", read_start, read_odd, 0},
    {"map-touch-64-pages", 0, fault, 0},
    {"fork-exec", 0, fork_exec, 0},
    {"create-write-unlink", create_start, create, 0},
};

static void worker(const struct op *op)
{
    pin(self);
    if (op->start)
        op->start();
    op->f();
    __atomic_add_fetch(&shared->ready, 1, __ATOMIC_SEQ_CST);
    while (!__atomic_load_n(&shared->go, __ATOMIC_ACQUIRE))
        usleep(1000);
    long n = 0;
    for (; !__atomic_load_n(&shared->stop, __ATOMIC_ACQUIRE); n++)
        op->f();
    shared->done[self] = n;
    if (op->end)
        op->end();
    _exit(0);
}

static double round_of(const struct op *op, int processes, long length)
{
    pid_t pid[MOST];
    memset(shared, 0, sizeof *shared);
    for (int i = 0; i < processes; i++) {
        self = i;
        pid[i] = fork();
        if (!pid[i])
            worker(op);
        check(pid[i] > 0, "fork");
    }
    while (__atomic_load_n(&shared->ready, __ATOMIC_ACQUIRE) < processes)
        usleep(1000);
    double start = now();
    __atomic_store_n(&shared->go, 1, __ATOMIC_RELEASE);
    usleep(length);
    __atomic_store_n(&shared->stop, 1, __ATOMIC_RELEASE);
    double time = now() - start;
    long sum = 0;
    for (int i = 0; i < processes; i++) {
        reap(pid[i]);
        sum += shared->done[i];
    }
    return sum / time * 1e6;
}

int main(int argc, char **argv)
{
    const char *only = getenv("ONLY"), *procs = getenv("PROCS"), *spin = getenv("SPIN");
    dir = argc > 1 ? argv[1] : "/tmp";
    shared = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    check(shared != MAP_FAILED, "mmap");
    for (unsigned i = 0; i < sizeof ops / sizeof *ops; i++)
        for (int p = 1; p <= MOST && p <= cores(); p *= 2) {
            double rate[ROUNDS];
            if ((only && strcmp(only, ops[i].name)) || (procs && atoi(procs) != p))
                continue;
            if (spin) {
                printf("SPIN begin\n");
                fflush(stdout);
                round_of(&ops[i], p, atof(spin) * 1e6);
                printf("SPIN end\n");
                fflush(stdout);
                continue;
            }
            for (int r = 0; r < ROUNDS; r++)
                rate[r] = round_of(&ops[i], p, LENGTH);
            qsort(rate, ROUNDS, sizeof *rate, ascending);
            printf("SCALE %s-x%d rate=%.1f lo=%.1f hi=%.1f\n", ops[i].name, p, rate[ROUNDS / 2], rate[0],
                   rate[ROUNDS - 1]);
            fflush(stdout);
        }
    return 0;
}
