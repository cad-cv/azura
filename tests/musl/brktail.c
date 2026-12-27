// A sleeping read whose buffer lies behind the break, in the last page of the
// heap, has to end with EFAULT once brk takes that page away. share_break asks
// mm_unused only up to the unrounded break. Fails on any number of CPUs.
#include "smp.h"
#define PAGE 4096UL
static int ends[2];
static char *buffer;
static atomic_int asleep, done;

static void *sleeper(void *arg)
{
    asleep = 1;
    assert(read(ends[0], buffer, 16) == -1 && errno == EFAULT);
    done = 1;
    return arg;
}

int main(void)
{
    char *old = (char *)syscall(SYS_brk, 0);
    char *base = (char *)(((uintptr_t)old + PAGE - 1) & ~(PAGE - 1));
    assert(!pipe(ends));
    assert((char *)syscall(SYS_brk, base + PAGE + 100) == base + PAGE + 100);
    buffer = base + PAGE + 2000; // mapped, but behind the break
    *buffer = 1;
    pthread_t t = start(sleeper, 0);
    while (!asleep)
        sched_yield();
    usleep(20000);
    assert((char *)syscall(SYS_brk, base + PAGE) == base + PAGE);
    usleep(200000);
    printf("woken=%d\n", done);
    assert(done);
    join(t);
    puts("brktail ok");
    return 0;
}
