// Atomicity between kernel and EL0 on different cores: wake-op, robust
// death, lost wakeups, barriers, and parallel pipe and file traffic.
#include "smp.h"

// musl installs no linux/ headers.
enum { FUTEX_WAIT, FUTEX_WAKE, FUTEX_WAKE_OP = 5, FUTEX_PRIVATE_FLAG = 128 };
#define ADD_ONE (1u << 28 | 1u << 12 | 0xfff) // add 1, wake again if old == -1

static int count;
static atomic_int word, gate;
static int a_flag, b_flag, seen_a, seen_b;

// The kernel's read-modify-write must not swallow an EL0 increment.
static void *adder(void *arg)
{
    for (int i = 0; i < 200000; i++)
        atomic_fetch_add(&word, 1);
    return arg;
}

static void wake_op(void)
{
    word = 0;
    pthread_t t = start(adder, 0);
    for (int i = 0; i < 20000; i++)
        assert(!syscall(SYS_futex, &gate, FUTEX_WAKE_OP | FUTEX_PRIVATE_FLAG, 1, (void *)1,
                        &word, ADD_ONE));
    join(t);
    assert(word == 220000);
    puts("wake-op ok");
}

// Compare-requeue reads the word. Mixed halves mean a torn kernel load.
static atomic_int quit;
static void *flip(void *arg)
{
    while (!quit) {
        atomic_store_explicit(&word, 0x01010101, memory_order_relaxed);
        atomic_store_explicit(&word, 0x02020202, memory_order_relaxed);
    }
    return arg;
}

static void tearing(void)
{
    static const int mixed[] = {0x02010101, 0x02020101, 0x02020201,
                                0x01020202, 0x01010202, 0x01010102};
    word = 0x01010101;
    pthread_t t = start(flip, 0);
    for (int i = 0; i < 60000; i++)
        assert(syscall(SYS_futex, &word, 4 | FUTEX_PRIVATE_FLAG, 0, NULL, &gate, mixed[i % 6]) == -1 &&
               errno == EAGAIN);
    quit = 1;
    join(t);
    puts("tearing ok");
}

// Every hand-off sleeps and wakes. A lost wakeup hangs here.
static void *relay(void *arg)
{
    int me = (long)arg;
    if (count > 1)
        pin(me);
    for (int i = 0; i < 5000; i++) {
        int v;
        while ((v = gate) % 2 != me)
            syscall(SYS_futex, &gate, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, v, NULL);
        gate++;
        syscall(SYS_futex, &gate, FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1);
    }
    return NULL;
}

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static long plain;
static int turn;

static void *contend(void *arg)
{
    for (int i = 0; i < 5000; i++) {
        pthread_mutex_lock(&lock);
        plain++;
        pthread_mutex_unlock(&lock);
    }
    for (int i = 0; i < 200; i++) {
        pthread_mutex_lock(&lock);
        while (turn % 4 != (long)arg)
            pthread_cond_wait(&cond, &lock);
        turn++;
        pthread_cond_broadcast(&cond);
        pthread_mutex_unlock(&lock);
    }
    return NULL;
}

// Owners die holding a shared robust mutex while others wait on it.
static void robust(void)
{
    struct { pthread_mutex_t m; int n; } *s =
        mmap(NULL, 4096, 3, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    pthread_mutexattr_t attr;
    assert(s != MAP_FAILED && !pthread_mutexattr_init(&attr));
    assert(!pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED));
    assert(!pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST));
    assert(!pthread_mutex_init(&s->m, &attr));
    int pid[4], status;
    for (int i = 0; i < 4; i++)
        if (!(pid[i] = fork())) {
            for (int j = 0; j < 40; j++) {
                int child = fork();
                if (!child) {
                    int err = pthread_mutex_lock(&s->m);
                    if (err == EOWNERDEAD)
                        err = pthread_mutex_consistent(&s->m);
                    if (err)
                        _exit(1);
                    s->n++;
                    _exit(0);
                }
                if (child < 0 || waitpid(child, &status, 0) != child || status)
                    _exit(2);
            }
            _exit(0);
        }
    for (int i = 0; i < 4; i++)
        assert(waitpid(pid[i], &status, 0) == pid[i] && !status);
    assert(s->n == 160);
    munmap(s, 4096);
    puts("robust ok");
}

// Store buffering. membarrier orders the peer that has no fence itself.
static void *peer(void *arg)
{
    (void)arg;
    for (int i = 1; i <= 3000; i++) {
        while (atomic_load(&gate) != i) {}
        __atomic_store_n(&b_flag, 1, __ATOMIC_RELAXED);
        atomic_signal_fence(memory_order_seq_cst);
        seen_a = __atomic_load_n(&a_flag, __ATOMIC_RELAXED);
        atomic_store(&word, i);
    }
    return NULL;
}

static void barriers(void)
{
    assert(!syscall(SYS_membarrier, 16, 0));
    gate = word = 0;
    pthread_t t = start(peer, 0);
    for (int i = 1; i <= 3000; i++) {
        a_flag = b_flag = 0;
        atomic_store(&gate, i);
        __atomic_store_n(&a_flag, 1, __ATOMIC_RELAXED);
        assert(!syscall(SYS_membarrier, 8, 0));
        seen_b = __atomic_load_n(&b_flag, __ATOMIC_RELAXED);
        while (atomic_load(&word) != i) {}
        assert(seen_a || seen_b);
    }
    join(t);
    puts("membarrier ok");
}

// Unrelated processes hammer pipes and one directory in parallel.
static void traffic(void)
{
    int pid[6], status;
    for (int i = 0; i < 6; i++)
        if (!(pid[i] = fork())) {
            int a[2], b[2];
            char name[32], c;
            assert(!pipe(a) && !pipe(b));
            int child = fork();
            if (!child) {
                close(a[1]);
                while (read(a[0], &c, 1) == 1)
                    assert(write(b[1], &c, 1) == 1);
                _exit(0);
            }
            close(a[0]);
            for (int j = 0; j < 1000; j++) {
                char out = j;
                assert(write(a[1], &out, 1) == 1 && read(b[0], &c, 1) == 1 && c == out);
                if (j % 10)
                    continue;
                snprintf(name, sizeof name, "/tmp/smp%d.%d", i, j);
                int fd = open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
                assert(fd >= 0 && write(fd, name, 8) == 8 && !close(fd) && !unlink(name));
            }
            close(a[1]);
            assert(waitpid(child, &status, 0) == child && !status);
            _exit(0);
        }
    for (int i = 0; i < 6; i++)
        assert(waitpid(pid[i], &status, 0) == pid[i] && !status);
    puts("traffic ok");
}

int main(void)
{
    count = cpus();
    printf("cpus=%d\n", count);
    wake_op();
    tearing();
    gate = 0;
    double begin = now();
    pthread_t t[4] = {start(relay, 0), start(relay, 1)};
    join(t[0]);
    join(t[1]);
    assert(gate == 10000);
    // Without a kick each wakeup waits for the idle CPU's next 10 ms tick.
    printf("relay %.2fs\n", now() - begin);
    assert(count == 1 || now() - begin < 6);
    for (long i = 0; i < 4; i++)
        t[i] = start(contend, i);
    for (int i = 0; i < 4; i++)
        join(t[i]);
    assert(plain == 20000 && turn == 800);
    puts("sleep-wake ok");
    robust();
    if (count > 1) // a spin per hand-off costs a whole tick on one CPU
        barriers();
    traffic();
    puts("smpfutex ok");
}
