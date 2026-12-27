// Stale translations: threads store to a range all the time while another one
// replaces it with mmap(MAP_FIXED), madvise and munmap + mmap of whole leaf
// tables. Other processes look for foreign stores in fresh frames. Forked
// children look for stores of the parent that still reach shared frames.
#include "smp.h"
#define PAGE 4096UL
#define SPAN (2UL << 20)
static atomic_int stop;
static char *area; // aligned

static void *storer(void *arg)
{
    unsigned long id = (unsigned long)arg, n = 0;
    while (!stop) {
        // One word per page, also in the page tables that come and go.
        for (size_t i = id % 7; i < 2 * SPAN / PAGE; i += 7)
            *(volatile unsigned long *)(area + i * PAGE + 8 * id) = 0xbad0000000000000 + n;
        n++;
    }
    return NULL;
}

static void checker(int id)
{
    unsigned seed = id;
    double end = now() + 6;
    while (now() < end) {
        size_t n = 1 + rand_r(&seed) % 600;
        unsigned long *p = mmap(NULL, n * PAGE, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        assert(p != MAP_FAILED);
        for (size_t i = 0; i < n * 512; i += 1) {
            assert(!p[i]);
            p[i] = i ^ 0x5555;
        }
        for (size_t i = 0; i < n * 512; i++)
            assert(p[i] == (i ^ 0x5555));
        assert(!munmap(p, n * PAGE));
    }
}

int main(void)
{
    printf("cpus=%d\n", cpus());
    fflush(stdout);
    int n = cpus(), status;
    pid_t pid[64];
    for (int i = 0; i < n / 2; i++) {
        assert((pid[i] = fork()) >= 0);
        if (!pid[i]) {
            checker(i + 1);
            _exit(0);
        }
    }
    area = mmap(NULL, 3 * SPAN, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(area != MAP_FAILED);
    area = (char *)(((uintptr_t)area + SPAN - 1) & ~(SPAN - 1));
    pthread_t t[64];
    int threads = n / 2 + 1;
    for (int i = 0; i < threads; i++)
        t[i] = start(storer, i);
    double end = now() + 5;
    for (unsigned round = 0; now() < end; round++) {
        int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED;
        switch (round % 5) {
        case 0: assert(mmap(area, 2 * SPAN, 3, flags, -1, 0) == area); break;
        case 1: assert(!madvise(area, 2 * SPAN, MADV_DONTNEED)); break;
        case 2: assert(mmap(area + SPAN, 9 * PAGE, 3, flags, -1, 0) == area + SPAN); break;
        case 3: assert(!madvise(area, 2 * SPAN, round % 2 ? MADV_HUGEPAGE : MADV_NOHUGEPAGE)); break;
        case 4:
            if (round % 50 != 4)
                break;
            pid_t child = fork();
            assert(child >= 0);
            if (!child) {
                unsigned long sum[2] = {0};
                for (int k = 0; k < 2; k++) {
                    for (size_t i = 0; i < 2 * SPAN; i += PAGE)
                        for (int w = 0; w < threads; w++)
                            sum[k] += *(unsigned long *)(area + i + 8 * w) * (i + w + 1);
                    usleep(300);
                }
                _exit(sum[0] != sum[1]);
            }
            assert(waitpid(child, &status, 0) == child && !status);
        }
    }
    stop = 1;
    for (int i = 0; i < threads; i++)
        join(t[i]);
    for (int i = 0; i < n / 2; i++)
        assert(waitpid(pid[i], &status, 0) == pid[i] && !status);
    puts("smpstale ok");
    return 0;
}
