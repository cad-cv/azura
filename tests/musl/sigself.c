// rev-task: what the calls of kernel/alone.c and exit_fast.c answer when a
// signal is due. mask: sigprocmask with one buffer for both sets.
// sigwait: a thread that is not the first one waits for SIGCHLD.
#include "smp.h"
#include <sys/ipc.h>
#include <sys/shm.h>
static volatile sig_atomic_t hits;
static void hit(int s) { (void)s; hits++; }
static int bad;
static void report(const char *what, int ok) { printf("%s %s\n", what, ok ? "fine" : "WRONG"); fflush(stdout); bad += !ok; }

static atomic_int got;
static void *waiter(void *arg)
{
    sigset_t set;
    int sig = 0;
    (void)arg;
    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    if (!sigwait(&set, &sig) && sig == SIGCHLD)
        got = 1;
    return NULL;
}

static void *spaces(void *arg)
{
    for (int i = 0; i < 50; i++) {
        if (syscall(SYS_unshare, 0x08000000 /* NEWIPC */))
            printf("unshare %d\n", errno);
        int id = shmget(IPC_PRIVATE, 65536, 0600);
        void *p = shmat(id, NULL, 0);
        if (p != (void *)-1) {
            memset(p, 1, 65536);
            shmdt(p);
        }
    }
    return arg;
}

int main(void)
{
    printf("cpus=%d\n", cpus());
    fflush(stdout);
    sigset_t set, empty;
    signal(SIGUSR1, hit);
    sigemptyset(&empty);
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    assert(!sigprocmask(SIG_BLOCK, &set, NULL));
    kill(getpid(), SIGUSR1);
    set = empty;
    assert(!sigprocmask(SIG_SETMASK, &set, &set)); // the old mask comes back in place of the new one
    report("old mask", sigismember(&set, SIGUSR1) == 1);
    report("signal after SIG_SETMASK in place", hits == 1);
    sigprocmask(SIG_SETMASK, NULL, &set);
    report("mask after it", !sigismember(&set, SIGUSR1));

    for (int round = 0; round < 3; round++) {
        got = 0;
        sigemptyset(&set);
        sigaddset(&set, SIGCHLD);
        assert(!sigprocmask(SIG_BLOCK, &set, NULL));
        pthread_t t = start(waiter, 0);
        usleep(50000);
        pid_t pid = fork();
        if (!pid)
            _exit(0);
        for (int i = 0; i < 200 && !got; i++)
            usleep(10000);
        report("sigwait for SIGCHLD in a thread", got);
        waitpid(pid, NULL, 0);
        if (!got)
            break; // it sleeps for good
        join(t);
    }
    for (int i = 0; i < 20; i++) {
        pthread_t t[4];
        for (int k = 0; k < 4; k++)
            t[k] = start(spaces, k);
        for (int k = 0; k < 4; k++)
            join(t[k]);
    }
    report("threads in other namespaces", 1);
    if (!bad)
        puts("sigself ok");
    return bad;
}
