// Exercise musl thread startup, TLS, key destructors and detach.
// main keeps all 64 workers alive through the identity check.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

static __thread long local = -1;
static long pid, ids[64];
static pthread_key_t key;
static pthread_barrier_t barrier;
static atomic_int finished;

static void destroy(void *p)
{
    assert((long)p == local);
    finished++;
}

static void *worker(void *arg)
{
    long i = (long)arg;
    assert(getpid() == pid && local == -1 && !pthread_getspecific(key));
    local = i;
    assert(!pthread_setspecific(key, arg));
    if (i <= 64) {
        ids[i-1] = syscall(SYS_gettid);
        errno = 100 + i;
        pthread_barrier_wait(&barrier);
        assert(errno == 100 + i);
    }
    assert(pthread_getspecific(key) == arg && local == i);
    return (void *)(i + 7);
}

// Use the musl raw trampoline so the public clone wrapper cannot filter thread flags.
extern int __clone(int (*)(void *), void *, int, void *, ...);
static atomic_int ran;

static int legacy_worker(void *arg)
{
    (void)arg;
    ran = 1;
    return 0;
}

static void legacy_clone(void)
{
    static _Alignas(16) char stack[16384];
    int parent_tid = 0;
    volatile int child_tid = -1;
    int tid = __clone(legacy_worker, stack + sizeof stack, 0x7d0f00, NULL,
                    &parent_tid, __builtin_thread_pointer(), &child_tid);
    assert(tid > 0 && tid == parent_tid);
    while (child_tid) sched_yield();
    assert(ran);
}

int main(void)
{
    pthread_t th[64];
    pid = getpid();
    legacy_clone();
    assert(syscall(SYS_clone, 0x7d0f00 | CLONE_NEWNS, 16, 0, 0, 0) == -1 && errno == EINVAL);
    assert(pid == syscall(SYS_gettid));
    assert(!pthread_key_create(&key, destroy));
    assert(!pthread_barrier_init(&barrier, NULL, 65));
    for (long i = 0; i < 64; i++)
        assert(!pthread_create(th+i, NULL, worker, (void *)(i+1)));
    pthread_barrier_wait(&barrier);
    for (long i = 0; i < 64; i++) {
        void *v;
        assert(ids[i] > 0 && ids[i] != pid);
        for (int j = 0; j < i; j++) assert(ids[j] != ids[i]);
        assert(!pthread_join(th[i], &v) && (long)v == i+8);
    }
    assert(local == -1 && !pthread_getspecific(key) && finished == 64);
    pthread_attr_t attr;
    assert(!pthread_attr_init(&attr));
    assert(!pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED));
    assert(!pthread_create(th, &attr, worker, (void *)65));
    while (finished != 65) sched_yield();
    puts("threads ok");
    return 0;
}
