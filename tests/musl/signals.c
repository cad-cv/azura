// Standard signal order, action flags, nonlocal exit and nested delivery.
// Also checks per-delivery page and kernel frame accounting.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>
static volatile sig_atomic_t depth, peak, count, order[2];
static sigjmp_buf env;

static int blocked(int n)
{
    sigset_t mask;
    assert(!sigprocmask(SIG_BLOCK, NULL, &mask));
    return sigismember(&mask, n);
}

static void nest(int n)
{
    assert(!blocked(n) && blocked(SIGUSR2));
    peak = ++depth;
    if (depth < 10)
        assert(!raise(n));
    depth--;
}

static void record(int n)
{
    if (count < 2)
        order[count] = n;
    count++;
    assert(blocked(n));
}

static void escape(int n)
{
    assert(blocked(n));
    siglongjmp(env, 1);
}

int main(void)
{
    struct sigaction sa = {.sa_handler=nest, .sa_flags=SA_NODEFER};
    sigaddset(&sa.sa_mask, SIGUSR2);
    assert(!sigaction(SIGUSR1, &sa, NULL));
    assert(!raise(SIGUSR1) && !depth && peak == 10 && !blocked(SIGUSR2));
    sa = (struct sigaction){.sa_handler=record, .sa_flags=SA_RESETHAND};
    sigaddset(&sa.sa_mask, SIGUSR2);
    assert(!sigaction(SIGUSR1, &sa, NULL) && !sigaction(SIGUSR2, &sa, NULL));
    sigset_t set, p;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigaddset(&set, SIGUSR2);
    sigaddset(&set, SIGKILL);
    sigaddset(&set, SIGSTOP);
    assert(!sigprocmask(SIG_BLOCK, &set, NULL) && !blocked(SIGKILL) && !blocked(SIGSTOP));
    assert(syscall(SYS_rt_sigaction, SIGKILL, &sa, 0, 8) == -1 && errno == EINVAL);
    assert(syscall(SYS_rt_sigaction, SIGSTOP, &sa, 0, 8) == -1 && errno == EINVAL);
    assert(!kill(0, SIGUSR2) && !kill(getpid(), SIGUSR1) && !raise(SIGUSR2));
    assert(!sigpending(&p) && sigismember(&p, SIGUSR1) && sigismember(&p, SIGUSR2));
    assert(!count && !sigprocmask(SIG_UNBLOCK, &set, NULL));
    assert(count == 2 && order[0] == SIGUSR1 && order[1] == SIGUSR2);
    assert(!sigaction(SIGUSR1, NULL, &sa) && sa.sa_handler == SIG_DFL);
    assert(signal(SIGUSR1, escape) == SIG_DFL);
    if (!sigsetjmp(env, 1)) {
        raise(SIGUSR1);
        assert(0);
    }
    assert(!blocked(SIGUSR1));
    assert(signal(SIGUSR1, record) == escape);
    long pages = syscall(10000), frame = syscall(10002);
    assert(frame == 16384 - 816);
    for (int i = 0; i < 10000; i++)
        assert(!syscall(SYS_tkill, getpid(), SIGUSR1));
    assert(count == 10002 && frame == syscall(10002) && pages == syscall(10000));
    puts("signals ok");
}
