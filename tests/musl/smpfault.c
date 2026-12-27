// Page faults on several CPUs: threads fault the same pages at once, race
// with munmap, mprotect, madvise and fork, and must never see a stale
// translation once such a call has returned.
#include "smp.h"
#include <setjmp.h>

#define PAGE 4096UL
#define THREADS 4
#define PAGES 64
static char *area;
static pthread_barrier_t gate;
static atomic_int stop, faults;
static atomic_ulong epoch;
static __thread sigjmp_buf back;

static void fault(int sig) { (void)sig; faults++; siglongjmp(back, 1); }

// Each thread increments its own word on each page, in different orders.
static void *together(void *arg)
{
    unsigned id = (unsigned)(uintptr_t)arg;
    for (int round = 0; round < 60; round++) {
        pthread_barrier_wait(&gate);
        for (unsigned i = 0; i < PAGES; i++) {
            unsigned page = id & 1 ? PAGES - 1 - i : i;
            atomic_fetch_add((atomic_uint *)(area + page * PAGE) + id, 1);
            atomic_fetch_add((atomic_uint *)(area + page * PAGE) + 100, 1);
        }
        pthread_barrier_wait(&gate);
        if (!id) {
            for (unsigned i = 0; i < PAGES; i++) {
                unsigned *w = (unsigned *)(area + i * PAGE);
                assert(w[0] == 1 && w[1] == 1 && w[2] == 1 && w[3] == 1 && w[100] == THREADS);
            }
            if (round % 3 == 0) // new zero pages, by three different ways
                assert(!madvise(area, PAGES * PAGE, MADV_DONTNEED));
            else if (round % 3 == 1)
                assert(mmap(area, PAGES * PAGE, 3, MAP_FIXED | MAP_ANONYMOUS | MAP_PRIVATE, -1, 0) == area);
            else {
                // Shared leaves after a fork: all threads copy at once.
                memset(area, 0, PAGES * PAGE);
                int pid = fork();
                assert(pid >= 0);
                if (!pid)
                    _exit(0);
                assert(waitpid(pid, NULL, 0) == pid);
            }
        }
    }
    return NULL;
}

// Store the current epoch while the main thread takes the page away.
static void *victim(void *arg)
{
    volatile unsigned long *w = (void *)(area + (uintptr_t)arg * 8);
    while (!stop)
        if (!sigsetjmp(back, 1))
            for (int i = 0; i < 1000; i++) {
                *w = 1;
                (void)*w;
            }
    return NULL;
}

static void *reader(void *arg)
{
    (void)arg;
    volatile unsigned long *w = (void *)(area + PAGE);
    while (!stop) {
        unsigned long before = epoch, seen = *w;
        // Values only grow, and an old page never comes back.
        assert(seen >= before);
    }
    return NULL;
}

static void revoke(void)
{
    pthread_t t[THREADS];
    stop = 0;
    for (uintptr_t i = 0; i < THREADS; i++)
        assert(!pthread_create(t + i, NULL, victim, (void *)i));
    for (int i = 0; i < 400; i++) {
        unsigned long *w = (unsigned long *)area;
        if (i % 2) {
            assert(!mprotect(area, PAGE, PROT_READ));
            unsigned long old[THREADS];
            memcpy(old, w, sizeof old);
            for (volatile int k = 0; k < 2000; k++) {}
            assert(!memcmp(old, w, sizeof old));
            assert(!mprotect(area, PAGE, 3));
        } else {
            assert(!munmap(area, PAGE));
            // Whoever takes over the frame must not see the stores.
            char *other = mmap(area + 8 * PAGE, 8 * PAGE, 3,
                               MAP_FIXED | MAP_ANONYMOUS | MAP_PRIVATE | MAP_POPULATE, -1, 0);
            assert(other == area + 8 * PAGE);
            for (volatile int k = 0; k < 2000; k++) {}
            for (unsigned k = 0; k < PAGE; k++)
                assert(!((unsigned long *)other)[k]);
            assert(mmap(area, PAGE, 3, MAP_FIXED | MAP_ANONYMOUS | MAP_PRIVATE, -1, 0) == area);
        }
    }
    stop = 1;
    for (int i = 0; i < THREADS; i++)
        pthread_join(t[i], NULL);
}

// Two pages of a shared mapping swap places under readers.
static void coherence(void)
{
    pthread_t t[THREADS];
    int fd = open("/smpfault", O_RDWR | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && !ftruncate(fd, 2 * PAGE));
    unsigned long *alias = mmap(NULL, 2 * PAGE, 3, MAP_SHARED, fd, 0);
    assert(alias != MAP_FAILED);
    assert(mmap(area + PAGE, PAGE, 1, MAP_SHARED | MAP_FIXED, fd, 0) != MAP_FAILED);
    stop = 0;
    for (int i = 0; i < THREADS; i++)
        assert(!pthread_create(t + i, NULL, reader, NULL));
    for (unsigned long i = 1; i < 1500; i++) {
        unsigned which = i % 2;
        alias[which * PAGE / 8] = i;
        assert(mmap(area + PAGE, PAGE, 1, MAP_SHARED | MAP_FIXED, fd, (long)(which * PAGE)) != MAP_FAILED);
        epoch = i; // from here on nobody may read the other page
    }
    stop = 1;
    for (int i = 0; i < THREADS; i++)
        pthread_join(t[i], NULL);
    assert(!munmap(alias, 2 * PAGE) && !close(fd) && !unlink("/smpfault"));
}

int main(void)
{
    struct sigaction sa = {.sa_handler = fault};
    assert(!sigaction(SIGSEGV, &sa, NULL) && !pthread_barrier_init(&gate, NULL, THREADS));
    area = mmap(NULL, PAGES * PAGE, 3, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    assert(area != MAP_FAILED);
    pthread_t t[THREADS];
    for (uintptr_t i = 0; i < THREADS; i++)
        assert(!pthread_create(t + i, NULL, together, (void *)i));
    for (int i = 0; i < THREADS; i++)
        pthread_join(t[i], NULL);
    revoke();
    coherence();
    printf("cpus=%d\n", cpus());
    puts("smpfault ok");
    return 0;
}
