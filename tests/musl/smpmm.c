// Translation coherence across cores. A stale TLB entry shows up here as a
// lost write, a missing fault, foreign data or a leaked page.
#include "smp.h"
#include <setjmp.h>

enum { SIZE = 4096 };
static int count;
static atomic_int stop, started, phase;
static atomic_long *word;
static __thread sigjmp_buf escape;
static atomic_long faults;

static void caught(int sig)
{
    (void)sig;
    faults++;
    siglongjmp(escape, 1);
}

static void *page(void *at, int prot)
{
    void *p = mmap(at, SIZE, prot, MAP_PRIVATE | MAP_ANONYMOUS | (at ? MAP_FIXED : 0), -1, 0);
    assert(p != MAP_FAILED);
    return p;
}

static void settle(int n)
{
    while (started < n)
        sched_yield();
}

// After mprotect returns, no CPU may still write through the old entry.
static void *writer(void *arg)
{
    started++;
    while (!stop)
        if (!sigsetjmp(escape, 1))
            for (;;) {
                atomic_fetch_add(word, 1);
                if (stop)
                    break;
            }
    return arg;
}

static void protection(void)
{
    word = page(NULL, 3);
    stop = started = 0;
    pthread_t t[8];
    int n = count > 1 ? count - 1 : 1;
    for (int i = 0; i < n; i++)
        t[i] = start(writer, i);
    settle(n);
    for (int i = 0; i < 300; i++) {
        assert(!mprotect(word, SIZE, PROT_READ));
        long before = *word;
        for (int j = 0; j < 2000; j++)
            assert(*word == before);
        assert(!mprotect(word, SIZE, 3));
        for (int j = 0; j < 100 && *word == before; j++)
            sched_yield();
    }
    stop = 1;
    for (int i = 0; i < n; i++)
        join(t[i]);
    munmap(word, SIZE);
    puts("mprotect ok");
}

// Replacing a page must be visible everywhere before mmap returns.
static void *reader(void *arg)
{
    started++;
    while (!stop) {
        int seen = phase;
        long value = *word;
        // The page changes before phase does, so it can only be newer.
        assert(value >= seen);
    }
    return arg;
}

static void replacement(void)
{
    word = page(NULL, 3);
    long *spare = page(NULL, 3);
    int fd = open("/tmp/smpmap", O_RDWR | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0 && !ftruncate(fd, 64 * SIZE));
    long *all = mmap(NULL, 64 * SIZE, 3, MAP_SHARED, fd, 0);
    assert(all != MAP_FAILED);
    stop = started = phase = 0;
    pthread_t t[8];
    for (int i = 0; i < count; i++)
        t[i] = start(reader, i);
    settle(count);
    for (long i = 1; i < 1500; i++) {
        long slot = i % 64;
        all[slot * SIZE / sizeof *all] = i;
        assert(mmap(word, SIZE, PROT_READ, MAP_SHARED | MAP_FIXED, fd, slot * SIZE) == word);
        phase = i;
        // Reuse the frame at once. A stale reader would see this junk.
        spare = page(spare, 3);
        *spare = -1;
    }
    stop = 1;
    for (int i = 0; i < count; i++)
        join(t[i]);
    munmap(all, 64 * SIZE);
    munmap(spare, SIZE);
    munmap(word, SIZE);
    close(fd);
    unlink("/tmp/smpmap");
    puts("remap ok");
}

// Threads increment private counters while the process forks. COW must not
// lose an increment, and a child must see one frozen value.
static struct { atomic_long n; char pad[SIZE - sizeof(long)]; } *cell;
static long totals[8];

static void *bump(void *arg)
{
    long i = (long)arg, n = 0;
    started++;
    while (!stop) {
        atomic_fetch_add(&cell[i].n, 1);
        atomic_fetch_add(&cell[8].n, 1); // every CPU faults on this page
        n++;
    }
    totals[i] = n;
    return NULL;
}

static void copying(void)
{
    cell = mmap(NULL, 9 * SIZE, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(cell != MAP_FAILED);
    stop = started = 0;
    pthread_t t[8];
    for (long i = 0; i < count; i++)
        t[i] = start(bump, i);
    settle(count);
    for (int i = 0; i < 150; i++) {
        int status, pid = fork();
        assert(pid >= 0);
        if (!pid) {
            long before[9];
            for (int j = 0; j < 9; j++)
                before[j] = cell[j].n;
            for (int k = 0; k < 200; k++)
                for (int j = 0; j < 9; j++)
                    if (cell[j].n != before[j])
                        _exit(1);
            _exit(0);
        }
        assert(waitpid(pid, &status, 0) == pid && !status);
    }
    stop = 1;
    long sum = 0;
    for (int i = 0; i < count; i++) {
        join(t[i]);
        assert(cell[i].n == totals[i]);
        sum += totals[i];
    }
    assert(cell[8].n == sum);
    munmap(cell, 9 * SIZE);
    puts("cow ok");
}

// Independent maps, unmaps and heap growth from every thread at once.
static void *churn(void *arg)
{
    long me = (long)arg + 1;
    for (int i = 0; i < 300; i++) {
        size_t len = (1 + i % 7) * SIZE;
        long *p = mmap(NULL, len, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        assert(p != MAP_FAILED);
        for (size_t j = 0; j < len / sizeof *p; j += 64) {
            assert(!p[j]);
            p[j] = me * i;
        }
        for (size_t j = 0; j < len / sizeof *p; j += 64)
            assert(p[j] == me * i);
        assert(!munmap(p, len));
        char *q = malloc(100 + i * 50);
        memset(q, me, 100 + i * 50);
        assert(q[99] == me);
        free(q);
    }
    return NULL;
}

static void churning(void)
{
    pthread_t t[8];
    for (int i = 0; i < 8; i++)
        t[i] = start(churn, i);
    for (int i = 0; i < 8; i++)
        join(t[i]);
}

int main(void)
{
    count = cpus();
    printf("cpus=%d\n", count);
    signal(SIGSEGV, caught);
    protection();
    replacement();
    copying();
    churning();
    long before = pages();
    replacement();
    copying();
    churning();
    // The allocator may keep one more or fewer spans, never pages per round.
    long lost = before - pages();
    printf("page drift=%ld\n", lost);
    assert(lost < 64);
    puts("smpmm ok");
}
