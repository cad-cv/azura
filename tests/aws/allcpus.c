// Runs on every CPU of the machine: one task that moves from CPU to CPU, then a
// thread on each of them that meets the others at a barrier. Sleeps instead of
// spinning, because a test host has fewer CPUs than its guest.
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define ROUNDS 5
static pthread_barrier_t barrier;
static unsigned met[ROUNDS];

static void pin(int cpu)
{
    size_t size = CPU_ALLOC_SIZE(1024);
    cpu_set_t *set = CPU_ALLOC(1024);
    CPU_ZERO_S(size, set);
    CPU_SET_S(cpu, size, set);
    if (sched_setaffinity(0, size, set) || sched_getcpu() != cpu) {
        printf("allcpus: not on CPU %d but %d\n", cpu, sched_getcpu());
        exit(1);
    }
    CPU_FREE(set);
}

static void *visit(void *arg)
{
    pin((long)arg);
    for (unsigned i = 0; i < ROUNDS; i++) {
        pthread_barrier_wait(&barrier);
        __atomic_fetch_add(&met[i], 1, __ATOMIC_RELAXED);
        if (sched_getcpu() != (long)arg)
            exit(1);
    }
    return NULL;
}

int main(void)
{
    long count = sysconf(_SC_NPROCESSORS_ONLN);
    pthread_t *threads = calloc(count, sizeof *threads);
    pthread_barrier_init(&barrier, NULL, count);
    for (long i = 0; i < count; i++)
        pin(i);
    for (long i = 0; i < count; i++)
        if (pthread_create(&threads[i], NULL, visit, (void *)i)) {
            perror("allcpus");
            return 1;
        }
    for (long i = 0; i < count; i++)
        pthread_join(threads[i], NULL);
    for (unsigned i = 0; i < ROUNDS; i++)
        if (met[i] != count)
            return 1;
    printf("allcpus ok, %ld\n", count);
    return 0;
}
