// Memory calls from more processes and threads than there are CPUs: maps,
// partial unmaps, protection, advice, brk, a growing stack and a tmpfs file.
// Checks contents, protection, sleepers that lose their buffer, and leaks.
#include "smp.h"
#include <setjmp.h>
#include <stdbool.h>

#define PAGE 4096UL
#define FILE_PAGES 40
static sigjmp_buf back;
static volatile sig_atomic_t faults;

static void fault(int sig) { (void)sig; faults++; siglongjmp(back, 1); }

static unsigned long *map(void *at, size_t pages, int prot)
{
    void *p = mmap(at, pages * PAGE, prot, MAP_PRIVATE | MAP_ANONYMOUS | (at ? MAP_FIXED : 0), -1, 0);
    assert(p != MAP_FAILED && (!at || p == at));
    return p;
}

#define WORD(p, i) (p)[(i) * (PAGE / 8) + (i) % 512]

// Maps, changes and unmaps ranges of its own, returns with all of them gone.
static void ranges(unsigned long id, int rounds, bool alone)
{
    unsigned seed = id;
    for (int round = 0; round < rounds; round++) {
        size_t n = 3 + rand_r(&seed) % 90, cut = 1 + rand_r(&seed) % (n - 2);
        unsigned long *p = map(NULL, n, 3), tag = id << 32 | (unsigned)round;
        for (size_t i = 0; i < n; i++) {
            assert(!WORD(p, i));
            WORD(p, i) = tag + i;
        }
        unsigned long *q = p + cut * PAGE / 8;
        assert(!mprotect(p, cut * PAGE, PROT_READ));
        for (size_t i = 0; i < n; i++)
            assert(WORD(p, i) == tag + i);
        assert(!mprotect(p, cut * PAGE, 3) && !madvise(q, PAGE, MADV_DONTNEED));
        for (size_t i = 0; i < n; i++) {
            assert(WORD(p, i) == (i == cut ? 0 : tag + i));
            WORD(p, i) = tag - i;
        }
        // A hole, then new memory over the hole and what is around it. Other
        // threads would map something of theirs into a real hole.
        if (alone)
            assert(!munmap(q, PAGE));
        else
            map(q, 1, PROT_NONE);
        for (size_t i = 0; i < n; i++)
            assert(i == cut || WORD(p, i) == tag - i);
        size_t from = cut ? cut - 1 : 0;
        map((char *)p + from * PAGE, n - from, 3);
        for (size_t i = 0; i < n; i++)
            assert(WORD(p, i) == (i >= from ? 0 : tag - i));
        assert(!munmap(p, n * PAGE));
    }
}

static void heap(unsigned long id)
{
    char *old = (char *)syscall(SYS_brk, 0);
    for (int i = 1; i < 30; i++) {
        size_t len = i * 3000;
        assert((char *)syscall(SYS_brk, old + len) == old + len);
        for (size_t at = 0; at < len; at += 512) {
            assert(!old[at]);
            old[at] = id;
        }
        assert((char *)syscall(SYS_brk, old) == old);
        // The page that holds the old end keeps its bytes.
        for (char *p = old; (uintptr_t)p % PAGE; p++)
            *p = 0;
    }
}

static void protect(void)
{
    unsigned long *p = map(NULL, 2, 3);
    p[0] = 1;
    for (int i = 0; i < 20; i++) {
        faults = 0;
        assert(!mprotect(p, PAGE, i % 2 ? PROT_NONE : PROT_READ));
        if (!sigsetjmp(back, 1))
            *(volatile unsigned long *)p = 2;
        assert(faults == 1 && !mprotect(p, PAGE, 3) && p[0] == 1);
    }
    assert(!munmap(p, 2 * PAGE));
    faults = 0;
    if (!sigsetjmp(back, 1))
        (void)*(volatile unsigned long *)p;
    assert(faults == 1);
}

static __attribute__((noinline)) int deep(int n)
{
    volatile char room[3 * PAGE];
    for (size_t i = 0; i < sizeof room; i += 1024) {
        room[i] = n;
    }
    int r = n ? deep(n - 1) : 0;
    for (size_t i = 0; i < sizeof room; i += 1024)
        assert(room[i] == (char)n);
    return r + 1;
}

static void files(int fd, unsigned long id)
{
    for (int round = 0; round < 12; round++) {
        unsigned long *all = mmap(NULL, FILE_PAGES * PAGE, PROT_READ, MAP_SHARED, fd, 0);
        unsigned long *own = mmap(NULL, FILE_PAGES * PAGE, 3, MAP_PRIVATE, fd, 0);
        assert(all != MAP_FAILED && own != MAP_FAILED);
        for (size_t i = round % 2; i < FILE_PAGES; i += 2) {
            assert(own[i * 512] == ~i);
            own[i * 512] = id;
        }
        for (size_t i = 0; i < FILE_PAGES; i++)
            assert(all[i * 512] == ~i && own[i * 512] == (i % 2 == (size_t)round % 2 ? id : ~i));
        assert(!munmap(own, FILE_PAGES * PAGE) && !munmap(all, FILE_PAGES * PAGE));
    }
}

static void processes(int fd, int n)
{
    pid_t pid[40];
    for (int i = 0; i < n; i++) {
        assert((pid[i] = fork()) >= 0);
        if (!pid[i]) {
            ranges(i + 1, 120, true);
            heap(i + 1);
            protect();
            assert(deep(20) == 21);
            files(fd, i + 1);
            _exit(0);
        }
    }
    for (int i = 0, status; i < n; i++)
        assert(waitpid(pid[i], &status, 0) == pid[i] && !status);
}

static int ends[2];
static char *lost;
static atomic_int asleep;

static void *sleeper(void *arg)
{
    asleep++;
    assert(read(ends[0], lost, PAGE) == -1 && errno == EFAULT);
    return arg;
}

static void *churn(void *arg)
{
    ranges((unsigned long)arg + 100, 60, false);
    return NULL;
}

// The threads share one lock, and one of them sleeps with a buffer.
static void threads(int n)
{
    pthread_t t[40];
    assert(!pipe(ends));
    for (int i = 0; i < n; i++)
        t[i] = start(churn, i);
    for (int i = 0; i < 20; i++) {
        lost = (char *)map(NULL, 1, 3);
        *lost = 1;
        asleep = 0;
        pthread_t s = start(sleeper, 0);
        while (!asleep)
            sched_yield();
        usleep(2000);
        if (i % 2)
            assert(!munmap(lost, PAGE));
        else
            assert(!mprotect(lost, PAGE, PROT_READ));
        join(s);
        if (!(i % 2))
            assert(!munmap(lost, PAGE));
    }
    for (int i = 0; i < n; i++)
        join(t[i]);
    assert(!close(ends[0]) && !close(ends[1]));
}

int main(void)
{
    struct sigaction sa = {.sa_handler = fault};
    int n = 2 * cpus() + 2, fd = open("/smpvm", O_CREAT | O_TRUNC | O_RDWR, 0600);
    n = n > 18 ? 18 : n;
    assert(!sigaction(SIGSEGV, &sa, NULL) && fd >= 0);
    for (size_t i = 0; i < FILE_PAGES; i++)
        assert(pwrite(fd, &(size_t){~i}, 8, i * PAGE) == 8);
    processes(fd, n);
    threads(n / 2 + 1);
    long before = pages();
    for (int i = 0; i < 3; i++) {
        processes(fd, n);
        threads(n / 2 + 1);
    }
    long gone = before - pages();
    printf("cpus=%d\npage drift=%ld\n", cpus(), gone);
    assert(gone < 64 && !close(fd) && !unlink("/smpvm"));
    puts("smpvm ok");
}
