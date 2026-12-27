// Reads and writes that sleep, wake and switch under a share of the kernel lock
// (kernel/handoff.c) against each other and against all that takes the lock:
// signals, exits, closed ends, moved tasks and tasks that sleep elsewhere.
#include "smp.h"
#include <sys/resource.h>

#define RECORDS 4000
#define CROWD 6
#define TRIPS 20000
static int many[2];
static atomic_int counts[CROWD * RECORDS], stop, signals;

static void hung(int sig)
{
    (void)sig;
    static const char text[] = "smppipe hung\n";
    write(2, text, sizeof text - 1);
    _exit(1);
}
static void hit(int sig) { (void)sig; signals++; }

// Several sleepers on both ends of one pipe. Every record arrives once and whole.
struct record { int id, copy[31]; };
static void *produce(void *arg)
{
    for (int i = 0; i < RECORDS; i++) {
        struct record r = {.id = (int)(long)arg * RECORDS + i};
        for (int k = 0; k < 31; k++)
            r.copy[k] = r.id;
        assert(write(many[1], &r, sizeof r) == sizeof r);
    }
    return NULL;
}
static void *consume(void *arg)
{
    struct record r;
    ssize_t n;
    while ((n = read(many[0], &r, sizeof r)) == sizeof r) {
        for (int k = 0; k < 31; k++)
            assert(r.copy[k] == r.id);
        counts[r.id]++;
    }
    assert(!n);
    return arg;
}
static void crowd(int size)
{
    pthread_t in[CROWD], out[CROWD];
    assert(!pipe(many) && (!size || fcntl(many[1], F_SETPIPE_SZ, size) == size));
    memset(counts, 0, sizeof counts);
    for (int i = 0; i < CROWD; i++) {
        out[i] = start(consume, i);
        in[i] = start(produce, i);
    }
    for (int i = 0; i < CROWD; i++)
        join(in[i]);
    assert(!close(many[1]));
    for (int i = 0; i < CROWD; i++)
        join(out[i]);
    assert(!close(many[0]));
    for (int i = 0; i < CROWD * RECORDS; i++)
        assert(counts[i] == 1);
}

// Two processes that only wait for each other. A negative core pins nothing.
struct pair { int to[2], from[2]; pid_t pid[2]; };
static struct pair play(int a, int b)
{
    struct pair p;
    assert(!pipe(p.to) && !pipe(p.from));
    for (int side = 0; side < 2; side++) {
        p.pid[side] = fork();
        assert(p.pid[side] >= 0);
        if (p.pid[side])
            continue;
        int in = side ? p.to[0] : p.from[0], out = side ? p.from[1] : p.to[1], x = 0;
        close(side ? p.to[1] : p.from[1]);
        close(side ? p.from[0] : p.to[0]);
        if ((side ? b : a) >= 0)
            pin(side ? b : a);
        if (!side)
            assert(write(out, &x, sizeof x) == sizeof x);
        for (int want = side ? 0 : 1; read(in, &x, sizeof x) == sizeof x; want += 2) {
            assert(x == want);
            x++;
            if (write(out, &x, sizeof x) != sizeof x)
                break;
        }
        _exit(0);
    }
    close(p.to[0]), close(p.to[1]), close(p.from[0]), close(p.from[1]);
    return p;
}
static double used; // by the children so far, in seconds
static pid_t collect(pid_t pid, int *status)
{
    struct rusage u;
    pid = wait4(pid, status, 0, &u);
    used += u.ru_utime.tv_sec + u.ru_stime.tv_sec + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6;
    return pid;
}
static void end(struct pair p, int first)
{
    int status;
    assert(!kill(p.pid[first], SIGKILL) && collect(p.pid[first], &status) == p.pid[first]);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    // The other one sees the end of the pipe or EPIPE by itself.
    assert(collect(p.pid[!first], &status) == p.pid[!first]);
    assert(!status || (WIFSIGNALED(status) && WTERMSIG(status) == SIGPIPE));
}

// Pairs that keep every core switching do not hold up others on their cores.
static void bystander(void)
{
    struct pair p[8];
    int n = cpus() < 8 ? cpus() : 8, late = 0, deaf = 0;
    for (int i = 0; i < n; i++)
        p[i] = play(i, i);
    pin(0);
    for (int i = 0; i < 100; i++) {
        double from = now();
        usleep(1000);
        late += now() - from > .005;
    }
    int tell[2];
    assert(!pipe(tell));
    pid_t pid = fork();
    if (!pid) { // sleeps in a call of its own until a signal ends it
        struct sigaction act = {.sa_handler = hit};
        assert(!sigaction(SIGUSR1, &act, NULL));
        sigset_t mask, open;
        sigemptyset(&open);
        sigemptyset(&mask);
        sigaddset(&mask, SIGUSR1);
        assert(!sigprocmask(SIG_BLOCK, &mask, NULL));
        for (;;)
            assert(write(tell[1], "x", 1) == 1 && sigsuspend(&open) == -1);
    }
    char c;
    assert(read(tell[0], &c, 1) == 1);
    for (int i = 0; i < 50; i++) {
        assert(!i || read(tell[0], &c, 1) == 1);
        usleep(500); // it sleeps by now
        double from = now();
        assert(!kill(pid, SIGUSR1) && read(tell[0], &c, 1) == 1);
        deaf += now() - from > .005;
        usleep(500);
        assert(!kill(pid, SIGUSR1));
    }
    assert(!kill(pid, SIGKILL) && waitpid(pid, NULL, 0) == pid);
    for (int i = 0; i < n; i++)
        end(p[i], i & 1);
    unsigned long all = ~0ul;
    assert(!syscall(SYS_sched_setaffinity, 0, sizeof all, &all));
    printf("late %d of 100, deaf %d of 50\n", late, deaf);
    assert(late < 50 && deaf < 25);
}

// Signals meet a sleeping reader. It gets EINTR or its byte, and loses none.
static int line[2], ack[2];
static void *listen_to(void *arg)
{
    for (int want = 0; want < TRIPS;) {
        unsigned char c;
        ssize_t n = read(line[0], &c, 1);
        assert(n == 1 || (n == -1 && errno == EINTR));
        if (n < 0)
            continue;
        assert(c == (unsigned char)want);
        want++;
        while ((n = write(ack[1], &c, 1)) != 1)
            assert(n == -1 && errno == EINTR);
    }
    stop = 1;
    return arg;
}
static void *talk(void *arg)
{
    for (int i = 0; i < TRIPS; i++) {
        unsigned char c = i;
        assert(write(line[1], &c, 1) == 1 && read(ack[0], &c, 1) == 1 && c == (unsigned char)i);
    }
    return arg;
}
static void interrupted(void)
{
    struct sigaction act = {.sa_handler = hit};
    assert(!sigaction(SIGUSR1, &act, NULL) && !pipe(line) && !pipe(ack));
    pthread_t r = start(listen_to, 0), w = start(talk, 0);
    while (!stop) {
        assert(!pthread_kill(r, SIGUSR1));
        for (volatile int i = 0; i < 2000; i++)
            ;
        sched_yield(); // on one core it would take a time slice every time
    }
    join(r);
    join(w);
    printf("%d signals\n", signals);
}

// Pairs that come and go, change cores and die in the middle of a trip.
static void churn(void)
{
    for (int i = 0; i < 150; i++) {
        int n = cpus();
        struct pair p = play(i % 3 ? i % n : -1, i % 3 ? (i + i % 2) % n : -1);
        unsigned long mask = 1ul << (i + 1) % n;
        for (volatile int k = 0; k < i * 200; k++)
            ;
        syscall(SYS_sched_setaffinity, p.pid[1], sizeof mask, &mask);
        if (i % 8 == 0) { // weighted tasks need the ordinary scheduler
            setpriority(PRIO_PROCESS, p.pid[0], 5);
            usleep(300);
        }
        end(p, i & 1);
    }
}

// A pair on one core shares its time, and both are charged for it.
static void charged(void)
{
    used = 0;
    double from = now();
    struct pair p = play(0, 0);
    usleep(200000);
    end(p, 0);
    double wall = now() - from;
    printf("charged %.0f of %.0f ms\n", used * 1e3, wall * 1e3);
    assert(used > wall * .3 && used < wall * 1.2);
}

int main(void)
{
    printf("cpus=%d\n", cpus());
    assert(signal(SIGALRM, hung) != SIG_ERR);
    alarm(50);
    crowd(0);
    crowd(4096);
    interrupted();
    churn();
    bystander();
    charged();
    puts("smppipe ok");
    return 0;
}
