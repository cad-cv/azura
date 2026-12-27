// Race private futex waits against wakes across shared-mm tasks.
// Test bitsets, both requeues, wake-op, deadlines and preemption.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

#define F(p,op,n,ts,q,v) syscall(SYS_futex,p,(op)|128,n,ts,q,v)
static atomic_int word, other, tid, stop, slept;
static atomic_ulong spins;

static void *spin(void *p)
{
    while (!stop) spins++;
    return p;
}

static void *sleeper(void *p)
{
    usleep(20000);
    slept = 1;
    return p;
}

static void *waiter(void *p)
{
    tid = syscall(SYS_gettid);
    assert(!F(&word,9,0,0,0,4));
    return p;
}

static void *race(void *p)
{
    int turn = !!p;
    for (int i = 0; i < 10000; i++) {
        while (word != turn) {
            int r = F(&word,0,!turn,0,0,0);
            assert(!r || errno == EAGAIN);
        }
        word = !turn;
        assert(F(&word,1,1,0,0,0) >= 0);
        if (!(i%7)) sched_yield();
    }
    return p;
}

int main(void)
{
    pthread_t t, a, b;
    assert(!pthread_create(&a, NULL, spin, NULL));
    assert(!pthread_create(&b, NULL, sleeper, NULL));
    for (int op = 3; op <= 5; op++) {
        tid = 0;
        assert(!pthread_create(&t, NULL, waiter, NULL));
        while (!tid || !syscall(10001, tid)) sched_yield();
        assert(F(&word,10,1,0,0,2) == 0);
        if (op == 5) {
            assert(F(&other,5,0,1,&word,0x10001000) == 1 && word == 1);
            word = 0;
        } else {
            assert(F(&word,op,0,1,&other,0) == 1);
            assert(!F(&word,1,1,0,0,0));
            assert(F(&other,10,1,0,0,4) == 1);
        }
        assert(!pthread_join(t, NULL));
    }
    assert(!pthread_join(b, NULL) && slept && spins);
    stop = 1;
    assert(!pthread_join(a, NULL));
    struct timespec ts = {0,1000000};
    assert(F(&word,0,0,&ts,0,0) == -1 && errno == ETIMEDOUT);
    assert(!pthread_create(&t, NULL, race, &t));
    race(NULL);
    assert(!pthread_join(t, NULL) && !word);
    puts("thfutex ok");
}
