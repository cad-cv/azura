// FUTEX_WAKE without FUTEX_PRIVATE_FLAG walks the regions of the space without
// its lock (futex_fast), while madvise, mmap and brk of other threads split,
// join and free regions under a share. Run on 4 or 8 CPUs.
#include "smp.h"
#define PAGE 4096UL
static atomic_int stop;
static int *word;

static void *walker(void *arg)
{
    (void)arg;
    long n = 0;
    while (!stop) {
        assert(syscall(SYS_futex, word, 1, 1, NULL, NULL, 0) == 0); // shared key
        n++;
    }
    return (void *)n;
}

static void *editor(void *arg)
{
    // Eight pages with gaps on both sides, so that nothing else joins them.
    char *p = mmap(NULL, 18 * PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(p != MAP_FAILED && !mprotect(p + PAGE, 16 * PAGE, 3));
    for (int i = 0; i < 60000 && !stop; i++) {
        // Splits into three, then joins them again: two regions are freed, and
        // nothing stops the other CPUs of this process meanwhile.
        assert(!madvise(p + 5 * PAGE, 4 * PAGE, MADV_DONTDUMP));
        assert(!madvise(p + 5 * PAGE, 4 * PAGE, MADV_DODUMP));
    }
    return arg;
}

int main(void)
{
    printf("cpus=%d\n", cpus());
    fflush(stdout);
    int n = cpus();
    pthread_t w[64], e[64];
    // The highest address, behind everything the editors change.
    word = mmap((void *)(200UL << 30), PAGE, 3, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    assert(word != MAP_FAILED);
    *word = 1;
    for (int i = 0; i < n; i++)
        w[i] = start(walker, i);
    for (int i = 0; i < n / 2 + 1; i++)
        e[i] = start(editor, i);
    for (int i = 0; i < n / 2 + 1; i++)
        join(e[i]);
    stop = 1;
    for (int i = 0; i < n; i++)
        join(w[i]);
    puts("smpwalk ok");
    return 0;
}
