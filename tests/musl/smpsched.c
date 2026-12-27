// Scheduling across cores: true parallelism, pinning, and stopping, killing
// or replacing threads that are executing EL0 code on another CPU.
#include "smp.h"

static atomic_int ball, ready, quit;
static atomic_long beats;
static int count;

// Hand-offs without system calls. One CPU needs a tick for each of these.
static void *rally(void *arg)
{
    long me = (long)arg;
    pin(me);
    for (int i = 0; i < 20000; i++) {
        while (ball != me) {}
        ball = !me;
    }
    return NULL;
}

static void *pinned(void *arg)
{
    pin((long)arg);
    for (int i = 0; i < 2000; i++) {
        unsigned cpu = 99, node = 99;
        assert(!syscall(SYS_getcpu, &cpu, &node, NULL));
        assert(cpu == (unsigned long)arg && !node);
        if (i % 16 == 0)
            sched_yield();
    }
    return NULL;
}

static void *migrate(void *arg)
{
    for (int i = 0; i < 2000; i++) {
        int want = (i + (long)arg) % count;
        unsigned cpu;
        pin(want);
        assert(!syscall(SYS_getcpu, &cpu, NULL, NULL) && cpu == (unsigned)want);
    }
    return NULL;
}

static void *spin(void *arg)
{
    ready++;
    while (!quit)
        beats++;
    return arg;
}

static void crew(int n)
{
    ready = 0;
    for (int i = 0; i < n; i++)
        start(spin, i);
    while (ready < n)
        sched_yield();
}

static void *replace(void *arg)
{
    (void)arg;
    execl("/bin/smpsched", "smpsched", "replaced", (char *)NULL);
    _exit(98);
}

// Kill groups in every way while their siblings are running elsewhere.
static void teardown(int mode)
{
    int go[2], status;
    char byte;
    assert(!pipe(go));
    int pid = fork();
    assert(pid >= 0);
    if (!pid) {
        crew(count);
        assert(write(go[1], "x", 1) == 1);
        if (mode == 0)
            _exit(7);
        if (mode == 1) {
            start(replace, 0);
        } else if (mode == 2) {
            *(volatile int *)8 = 1;
        }
        for (;;) {}
    }
    assert(read(go[0], &byte, 1) == 1);
    if (mode == 3)
        assert(!kill(pid, SIGKILL));
    assert(waitpid(pid, &status, 0) == pid);
    int want[] = {7, 42};
    if (mode < 2)
        assert(WIFEXITED(status) && WEXITSTATUS(status) == want[mode]);
    else
        assert(WIFSIGNALED(status) && WTERMSIG(status) == (mode == 2 ? SIGSEGV : SIGKILL));
    close(go[0]);
    close(go[1]);
}

static void *count_shared(void *arg)
{
    for (;;)
        (*(atomic_long *)arg)++;
}

// A stop reported to the parent must mean that no thread still runs.
static void stopping(void)
{
    atomic_long *shared = mmap(NULL, 4096, 3, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(shared != MAP_FAILED);
    int status, pid = fork();
    assert(pid >= 0);
    if (!pid) {
        for (int i = 1; i < count; i++)
            start(count_shared, (long)shared);
        count_shared(shared);
    }
    for (int i = 0; i < 20; i++) {
        long before = *shared;
        while (*shared == before)
            sched_yield();
        assert(!kill(pid, SIGSTOP));
        assert(waitpid(pid, &status, WUNTRACED) == pid && WIFSTOPPED(status));
        before = *shared;
        usleep(3000);
        assert(*shared == before);
        assert(!kill(pid, SIGCONT));
    }
    assert(!kill(pid, SIGKILL) && waitpid(pid, &status, 0) == pid);
    munmap(shared, 4096);
}

static atomic_int hits;
static void hit(int sig) { (void)sig; hits++; }

static void *target(void *arg)
{
    (void)arg;
    ready = 1;
    while (!quit) {}
    return NULL;
}

// Signals reach a thread that never enters the kernel by itself.
static void signals(void)
{
    signal(SIGUSR1, hit);
    ready = quit = 0;
    pthread_t t = start(target, 0);
    while (!ready)
        sched_yield();
    for (int i = 1; i <= 200; i++) {
        assert(!pthread_kill(t, SIGUSR1));
        while (hits < i)
            sched_yield();
    }
    quit = 1;
    join(t);
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "replaced"))
        return 42;
    count = cpus();
    printf("cpus=%d\n", count);
    unsigned long bad = 1ul << count;
    errno = 0;
    assert(count == 8 || (syscall(SYS_sched_setaffinity, 0, sizeof bad, &bad) == -1 && errno == EINVAL));
    if (count > 1) {
        double begin = now();
        pthread_t a = start(rally, 0), b = start(rally, 1);
        join(a);
        join(b);
        // 40000 hand-offs would take minutes at one per 10 ms tick.
        assert(now() - begin < 10);
        puts("parallel ok");
    }
    pthread_t t[8];
    for (int i = 0; i < count; i++)
        t[i] = start(pinned, i);
    for (int i = 0; i < count; i++)
        join(t[i]);
    for (int i = 0; i < 6; i++)
        t[i] = start(migrate, i);
    for (int i = 0; i < 6; i++)
        join(t[i]);
    puts("affinity ok");
    for (int mode = 0; mode < 4; mode++)
        teardown(mode); // warm page tables and heap before counting
    long before = pages();
    for (int i = 0; i < 40; i++)
        teardown(i % 4);
    assert(pages() == before);
    puts("teardown ok");
    stopping();
    signals();
    puts("smpsched ok");
}
