// More faulting processes and threads than CPUs: fills, copies after fork, blocks of 2 MiB,
// protection changes and unmapping by one thread while the others store. Every
// value is checked, and no page may be lost.
#include "smp.h"
#include <setjmp.h>
#define PAGE 4096L
#define N 1536 // pages, 6 MiB
static char *area;
static atomic_int stop, faults;
static __thread sigjmp_buf back;
static void fault(int s) { (void)s; faults++; siglongjmp(back, 1); }
static void *writer(void *arg)
{
    long id = (long)arg, seed = id;
    while (!stop) {
        seed = seed * 1103515245 + 12345 & 0x7fffffff;
        volatile long *w = (long *)(area + (seed >> 8) % N * PAGE) + id;
        if (!sigsetjmp(back, 1)) {
            long v = *w;
            assert(!v || v == ((long)w ^ id));
            *w = (long)w ^ id;
            v = w[256]; // once, the page may go at any time
            assert(!v || v == ~(long)w);
            w[256] = ~(long)w;
        }
    }
    return NULL;
}
static void one(int k)
{
    area = mmap((void *)0x2000000000L, N * PAGE, 3, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    assert(area != MAP_FAILED);
    signal(SIGSEGV, fault);
    if (k & 1) madvise(area, N * PAGE, MADV_HUGEPAGE);
    pthread_t t[3];
    for (long i = 0; i < 3; i++) t[i] = start(writer, i);
    double end = now() + 2;
    for (int j = k; now() < end; j++) {
        long at = j * 131 % N, len = 1 + j * 7 % 600;
        if (at + len > N) len = N - at;
        char *p = area + at * PAGE;
        switch (j % 5) {
        case 0: assert(!mprotect(p, len * PAGE, PROT_READ)); assert(!mprotect(p, len * PAGE, 3)); break;
        case 1: assert(mmap(p, len * PAGE, 3, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == p);
                if (k & 1) madvise(p, len * PAGE, MADV_HUGEPAGE); break;
        case 2: assert(!madvise(p, len * PAGE, MADV_DONTNEED)); break;
        case 3: assert(!munmap(p, len * PAGE)); usleep(50);
                assert(mmap(p, len * PAGE, 3, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == p); break;
        default: {
            pid_t pid = fork();
            assert(pid >= 0);
            if (!pid) { // the copy must not change under us
                static long sum[2];
                for (int r = 0; r < 2; r++) for (long i = 0; i < N; i += 3) for (int c = 0; c < 3; c++) sum[r] = sum[r] * 31 + ((long *)(area + i * PAGE))[c];
                for (long i = 0; i < N; i += 5) ((long *)(area + i * PAGE))[9] = i;
                for (long i = 0; i < N; i += 5) assert(((long *)(area + i * PAGE))[9] == i);
                _exit(sum[0] != sum[1]);
            }
            int st;
            assert(waitpid(pid, &st, 0) == pid && !st);
            for (long i = 0; i < N; i += 5) assert(((volatile long *)(area + i * PAGE))[9] == 0);
        }}
    }
    stop = 1;
    for (int i = 0; i < 3; i++) join(t[i]);
    munmap(area, N * PAGE);
}
int main(void)
{
    setbuf(stdout, NULL);
    printf("cpus=%d\n", cpus());
    int n = cpus(), st;
    long before = 0;
    for (int r = 0; r < 3; r++) {
        for (int i = 0; i < n; i++) if (!fork()) { one(i); _exit(0); }
        for (int i = 0; i < n; i++) assert(wait(&st) > 0 && !st);
        long p = pages();
        printf("pages %ld\n", p);
        if (r == 1) before = p;
        if (r == 2) assert(before - p < 200);
    }
    puts("smptouch ok");
}
