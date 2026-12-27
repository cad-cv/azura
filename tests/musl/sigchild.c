// Fork and exec inheritance, child notifications and automatic reaping.
// Re-exec the same image to inspect the new disposition table and stack.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
static volatile sig_atomic_t events, last, code;
static char alt[16384];
static void note(int sig, siginfo_t *i, void *ctx)
{
    (void)ctx;
    assert(sig == SIGCHLD && i->si_signo == sig);
    last = i->si_status;
    code = i->si_code;
    events++;
}

static void caught(int);
static void inspect(int execed)
{
    stack_t s;
    struct sigaction a;
    sigset_t set;
    assert(!sigaction(SIGUSR1,NULL,&a) && a.sa_handler == (execed ? SIG_DFL : caught));
    assert(!sigaction(SIGUSR2,NULL,&a) && a.sa_handler == SIG_IGN);
    assert(!sigaction(SIGCHLD,NULL,&a));
    if (execed)
        assert(a.sa_handler == SIG_DFL);
    else
        assert(a.sa_sigaction == note);
    assert(!sigprocmask(SIG_BLOCK,NULL,&set) && sigismember(&set,SIGUSR1));
    assert(!sigpending(&set) && sigismember(&set,SIGUSR1) == execed);
    assert(!sigaltstack(NULL,&s));
    if (execed)
        assert(s.ss_flags == SS_DISABLE);
    else
        assert(!s.ss_flags && s.ss_sp == alt && s.ss_size == sizeof alt);
    struct itimerval t;
    assert(!getitimer(ITIMER_REAL,&t) && !t.it_value.tv_sec && !t.it_value.tv_usec);
}

static void caught(int n) { (void)n; }

int main(int argc, char **argv)
{
    if (argc == 1 && !strcmp(argv[0],"after")) {
        inspect(1);
        return 42;
    }
    struct sigaction a = {.sa_sigaction=note, .sa_flags=SA_SIGINFO|SA_NOCLDSTOP|SA_RESTART};
    assert(!sigaction(SIGCHLD,&a,NULL));
    assert(signal(SIGUSR1,caught) == SIG_DFL && signal(SIGUSR2,SIG_IGN) == SIG_DFL);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set,SIGUSR1);
    assert(!sigprocmask(SIG_BLOCK,&set,NULL) && !raise(SIGUSR1));
    assert(!sigaltstack(&(stack_t){.ss_sp=alt,.ss_size=sizeof alt},NULL));
    assert(!setitimer(ITIMER_REAL,&(struct itimerval){.it_value={60,0}},NULL));
    int c = fork(), st;
    assert(c >= 0);
    if (!c) {
        inspect(0);
        assert(!raise(SIGSTOP));
        assert(!raise(SIGUSR1));
        execl("/bin/sigchild","after",(char *)NULL);
        _exit(90);
    }
    assert(waitpid(c,&st,WUNTRACED) == c && st == ((SIGSTOP<<8)|127) && !events);
    assert(!kill(c,SIGCONT) && !events);
    assert(waitpid(c,&st,0) == c && st == (42<<8));
    assert(events == 1 && last == 42 && code == CLD_EXITED);
    for (int i=0; i<2; i++) {
        a.sa_flags = SA_SIGINFO|SA_RESTART|SA_NOCLDWAIT;
        if (i)
            a = (struct sigaction){.sa_handler=SIG_IGN};
        assert(!sigaction(SIGCHLD,&a,NULL));
        c = fork();
        assert(c >= 0);
        if (!c) {
            usleep(30000);
            _exit(7);
        }
        assert(waitpid(c,&st,WNOHANG) == 0);
        assert(waitpid(c,&st,0) == -1 && errno == ECHILD);
        assert(events == 2 && last == 7);
    }
    puts("sigchild ok");
}
