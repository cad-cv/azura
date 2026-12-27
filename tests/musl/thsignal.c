// Check shared and directed signal selection and synchronous faults.
// Each worker installs an independent alternate stack.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

static sigset_t set;
static atomic_int tid[2], hits, last, phase;
static char stacks[2][32768];
static _Thread_local int index_no = -1;

static void handler(int sig, siginfo_t *si, void *ctx)
{
    char byte;
    int id = syscall(SYS_gettid);
    int i = index_no;
    assert(i >= 0 && tid[i] == id);
    assert((uintptr_t)&byte - (uintptr_t)stacks[i] < sizeof stacks[i]);
    if (sig == SIGSEGV) {
        assert(!si->si_addr);
#ifdef __x86_64__
        ((ucontext_t *)ctx)->uc_mcontext.gregs[REG_RIP] += 2;
#else
        ((ucontext_t *)ctx)->uc_mcontext.pc += 4;
#endif
    }
    last = id;
    hits++;
}

static void *worker(void *arg)
{
    int i = index_no = (long)arg;
    stack_t ss = {.ss_sp=stacks[i], .ss_size=sizeof stacks[i]};
    assert(!sigaltstack(&ss, NULL));
    sigset_t both = set, after, empty;
    sigemptyset(&empty);
    sigaddset(&both, SIGUSR2);
    assert(!pthread_sigmask(SIG_BLOCK, &both, NULL));
    tid[i] = syscall(SYS_gettid);
    if (!i) {
        assert(ppoll(NULL, 0, NULL, &empty) == -1 && errno == EINTR);
        assert(!pthread_sigmask(SIG_BLOCK, NULL, &after) && sigismember(&after, SIGUSR1));
        while (phase < 1) sched_yield();
#ifdef __x86_64__
        asm volatile("mov (%0), %%eax" :: "D"(0UL) : "rax", "memory");
#else
        asm volatile("ldr xzr, [%0]" :: "r"(0UL) : "memory");
#endif
        phase = 2;
        while (phase < 3) sched_yield();
    } else {
        assert(sigsuspend(&set) == -1 && errno == EINTR);
        assert(!pthread_sigmask(SIG_BLOCK, NULL, &after) && sigismember(&after, SIGUSR2));
        while (phase < 3) sched_yield();
        int sig;
        assert(!sigwait(&set, &sig) && sig == SIGUSR1);
        phase = 4;
    }
    return NULL;
}

int main(void)
{
    struct sigaction a = {.sa_sigaction=handler, .sa_flags=SA_ONSTACK|SA_SIGINFO};
    assert(!sigaction(SIGUSR1, &a, NULL));
    assert(!sigaction(SIGUSR2, &a, NULL));
    assert(!sigaction(SIGSEGV, &a, NULL));
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    assert(!pthread_sigmask(SIG_BLOCK, &set, NULL));
    pthread_t t[2];
    for (long i = 0; i < 2; i++) assert(!pthread_create(t+i, NULL, worker, (void *)i));
    while (!tid[0] || !tid[1]) sched_yield();
    assert(!kill(getpid(), SIGUSR1));
    while (hits < 1) sched_yield();
    assert(last == tid[0] && hits == 1);
    assert(syscall(SYS_tgkill, 999, tid[1], 0) == -1 && errno == ESRCH);
    assert(syscall(SYS_tkill, 999, 0) == -1 && errno == ESRCH);
    assert(!syscall(SYS_tgkill, getpid(), tid[1], SIGUSR2));
    while (hits < 2) sched_yield();
    assert(last == tid[1] && hits == 2);
    phase = 1;
    while (phase < 2) sched_yield();
    assert(last == tid[0] && hits == 3);
    phase = 3;
    assert(!pthread_join(t[0], NULL));
    assert(!kill(getpid(), SIGUSR1));
    assert(!pthread_join(t[1], NULL) && phase == 4 && hits == 3);
    stack_t ss;
    assert(!sigaltstack(NULL, &ss) && (ss.ss_flags & SS_DISABLE));
    puts("thsignal ok");
}
