// Run mixed blocking calls for ten guest seconds and exhaust task slots.
// main requires one clean join per successful create and recovery.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t c = PTHREAD_COND_INITIALIZER;
static int fd[2], start, ops[32];

static void *worker(void *arg)
{
    long i = (long)arg;
    assert(!pthread_mutex_lock(&m));
    while (!start) assert(!pthread_cond_wait(&c, &m));
    while (start == 1) {
        ops[i]++;
        assert(!pthread_mutex_unlock(&m));
        char ch;
        assert(write(fd[1], "a", 1) == 1);
        assert(read(fd[0], &ch, 1) == 1 && ch == 'a');
        usleep(20000);
        assert(!pthread_mutex_lock(&m));
    }
    assert(!pthread_mutex_unlock(&m));
    return arg;
}

static void set(int state)
{
    assert(!pthread_mutex_lock(&m));
    start = state;
    assert(!pthread_cond_broadcast(&c));
    assert(!pthread_mutex_unlock(&m));
}

int main(void)
{
    pthread_t t[128];
    assert(!pipe(fd));
    for (long i = 0; i < 32; i++) assert(!pthread_create(t+i, NULL, worker, (void *)i));
    set(1);
    assert(!sleep(10));
    set(2);
    for (int i = 0; i < 32; i++) {
        assert(!pthread_join(t[i], NULL));
        assert(ops[i] > 1);
    }
    set(0);
    for (int i = 0; i < 127; i++) assert(!pthread_create(t+i, NULL, worker, NULL));
    assert(syscall(10003) == 128);
    assert(pthread_create(t+127, NULL, worker, NULL) == EAGAIN);
    set(2);
    for (int i = 0; i < 127; i++) assert(!pthread_join(t[i], NULL));
    assert(syscall(10003) == 1);
    assert(!pthread_create(t, NULL, worker, NULL));
    assert(!pthread_join(t[0], NULL));
    puts("thstress ok");
}
