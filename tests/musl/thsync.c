// Test contended synchronization and robust owner recovery.
// main joins each cohort before reusing its thread handles.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER, robust;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static pthread_barrier_t bar;
static pthread_rwlock_t rw = PTHREAD_RWLOCK_INITIALIZER;
static pthread_once_t once = PTHREAD_ONCE_INIT;
static sem_t sem;
static int counter, value, ready;
static atomic_int initialized, arrived;

static void init(void) { initialized++; }

static void *count(void *p)
{
    assert(!pthread_once(&once, init));
    for (int i = 0; i < 100000; i++) {
        assert(!pthread_mutex_lock(&lock));
        counter++;
        assert(!pthread_mutex_unlock(&lock));
    }
    assert(!pthread_rwlock_wrlock(&rw));
    value++;
    assert(!pthread_rwlock_unlock(&rw));
    assert(!pthread_rwlock_rdlock(&rw));
    assert(value >= 1 && value <= 8);
    assert(!pthread_rwlock_unlock(&rw));
    return p;
}

static void *rounds(void *p)
{
    for (int i = 1; i <= 1000; i++) {
        arrived++;
        int r = pthread_barrier_wait(&bar);
        assert(!r || r == PTHREAD_BARRIER_SERIAL_THREAD);
        assert(arrived >= 16*i);
    }
    return p;
}

static void *produce(void *p)
{
    for (int i = 1; i <= 200; i++) {
        assert(!pthread_mutex_lock(&lock));
        while (ready) assert(!pthread_cond_wait(&cond, &lock));
        ready = i;
        assert(!pthread_cond_signal(&cond));
        assert(!pthread_mutex_unlock(&lock));
    }
    usleep(2000);
    assert(!sem_post(&sem));
    assert(!pthread_mutex_lock(&robust));
    return p;
}

int main(void)
{
    pthread_t t[16];
    for (int i = 0; i < 8; i++) assert(!pthread_create(t+i, NULL, count, NULL));
    for (int i = 0; i < 8; i++) assert(!pthread_join(t[i], NULL));
    assert(counter == 800000 && initialized == 1 && value == 8);
    assert(!pthread_barrier_init(&bar, NULL, 16));
    for (int i = 0; i < 16; i++) assert(!pthread_create(t+i, NULL, rounds, NULL));
    for (int i = 0; i < 16; i++) assert(!pthread_join(t[i], NULL));
    assert(arrived == 16000);
    pthread_mutexattr_t a;
    assert(!pthread_mutexattr_init(&a));
    assert(!pthread_mutexattr_setrobust(&a, PTHREAD_MUTEX_ROBUST));
    assert(!pthread_mutex_init(&robust, &a));
    assert(!sem_init(&sem, 0, 0));
    assert(!pthread_create(t, NULL, produce, NULL));
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 5;
    for (int i = 1; i <= 200; i++) {
        assert(!pthread_mutex_lock(&lock));
        while (!ready) assert(!pthread_cond_timedwait(&cond, &lock, &ts));
        assert(ready == i);
        ready = 0;
        assert(!pthread_cond_signal(&cond));
        assert(!pthread_mutex_unlock(&lock));
    }
    assert(!sem_timedwait(&sem, &ts));
    clock_gettime(CLOCK_REALTIME, &ts);
    assert(sem_timedwait(&sem, &ts) == -1 && errno == ETIMEDOUT);
    assert(!pthread_join(*t, NULL));
    assert(pthread_mutex_lock(&robust) == EOWNERDEAD);
    assert(!pthread_mutex_consistent(&robust));
    assert(!pthread_mutex_unlock(&robust));
    puts("thsync ok");
}
