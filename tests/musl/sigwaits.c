// Exercise atomic temporary masks, queued values and interruptible waits.
// Tests both sides of SA_RESTART with a real pipe and scripted console.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <sys/select.h>
#include <sys/epoll.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#include <time.h>
static volatile sig_atomic_t hits, terminal;

static void record(int n)
{
    assert(n == SIGUSR1 || n == SIGALRM);
    hits++;
    if (terminal)
        assert(write(1,"continue?\n",10) == 10);
}

static void arm(void)
{
    struct itimerval t = {{0,0},{0,30000}};
    assert(!setitimer(ITIMER_REAL, &t, NULL));
}

static void atomic_waits(void)
{
    sigset_t mask, empty, current;
    sigemptyset(&empty);
    mask = empty;
    sigaddset(&mask, SIGUSR1);
    assert(!sigprocmask(SIG_BLOCK, &mask, NULL));
    for (int i=0; i<30; i++) {
        assert(!raise(SIGUSR1));
        int r = i%3 == 0 ? sigsuspend(&empty) : i%3 == 1 ?
            ppoll(NULL,0,NULL,&empty) : pselect(0,NULL,NULL,NULL,NULL,&empty);
        assert(r == -1 && errno == EINTR && hits == i+1);
        assert(!sigprocmask(SIG_BLOCK,NULL,&current) && sigismember(&current,SIGUSR1));
    }
    int ep = epoll_create1(EPOLL_CLOEXEC), pair[2];
    assert(ep >= 0 && !pipe(pair));
    struct epoll_event e = {.events=EPOLLIN,.data.u64=1234};
    assert(!epoll_ctl(ep,EPOLL_CTL_ADD,pair[0],&e));
    assert(!raise(SIGUSR1));
    assert(epoll_pwait(ep,&e,1,-1,&empty) == -1 && errno == EINTR && hits == 31);
    assert(!sigprocmask(SIG_BLOCK,NULL,&current) && sigismember(&current,SIGUSR1));
    assert(!epoll_wait(ep,&e,1,0));
    assert(!raise(SIGUSR1));
    assert(syscall(SYS_epoll_pwait2,ep,&e,1,NULL,&empty,8) == -1 && errno == EINTR && hits == 32);
    assert(write(pair[1],"e",1) == 1);
    e.data.u64 = 0;
    assert(epoll_wait(ep,&e,1,100) == 1 && e.events == EPOLLIN && e.data.u64 == 1234);
    assert(!close(pair[0]) && !epoll_wait(ep,&e,1,0));
    assert(!close(pair[1]) && !close(ep));
    siginfo_t info;
    assert(!raise(SIGUSR1));
    assert(sigtimedwait(&mask,&info,NULL) == SIGUSR1 && info.si_pid == getpid());
    assert(!syscall(SYS_tgkill,getpid(),getpid(),SIGUSR1));
    assert(sigtimedwait(&mask,&info,NULL) == SIGUSR1 && info.si_code == SI_TKILL);
    assert(syscall(SYS_tgkill,getpid(),getpid()+1,SIGUSR1) == -1 && errno == ESRCH);
    assert(sigtimedwait(&mask,NULL,&(struct timespec){0,1000000}) == -1 && errno == EAGAIN);
    sigaddset(&mask, SIGRTMIN);
    assert(!sigprocmask(SIG_BLOCK, &mask, NULL));
    for (int j=1; j<=3; j++) {
        siginfo_t queued = {.si_code=SI_QUEUE};
        queued.si_value.sival_int = j;
        assert(!syscall(SYS_rt_sigqueueinfo,getpid(),SIGRTMIN,&queued));
    }
    for (int j=1; j<=3; j++)
        assert(sigtimedwait(&mask,&info,NULL) == SIGRTMIN && info.si_value.sival_int == j);
    assert(!sigprocmask(SIG_SETMASK,&empty,NULL));
}

int main(void)
{
    assert(signal(SIGUSR1, record) == SIG_DFL);
    atomic_waits();
    int p[2], status;
    assert(!pipe(p));
    char b;
    for (int restart=0; restart<2; restart++) {
        struct sigaction a = {.sa_handler=record, .sa_flags=restart ? SA_RESTART : 0};
        assert(!sigaction(SIGALRM,&a,NULL));
        int c = fork();
        assert(c >= 0);
        if (!c) {
            usleep(150000);
            assert(write(p[1],"p",1) == 1);
            _exit(0);
        }
        int before = hits;
        arm();
        int r = read(p[0],&b,1);
        if (!restart) {
            assert(r == -1 && errno == EINTR);
            r = read(p[0],&b,1);
        }
        assert(r == 1 && b == 'p' && hits == before+1);
        assert(waitpid(c,&status,0) == c && !status);
        terminal = restart;
        arm();
        r = read(0,&b,1);
        if (restart)
            assert(r == 1 && b == '\n');
        else
            assert(r == -1 && errno == EINTR);
        assert(hits == before+2);
        terminal = 0;
    }
    for (int i=0; i<2; i++) {
        struct timespec req = {1,0}, rem = {0};
        arm();
        long r = i ? syscall(SYS_clock_nanosleep,CLOCK_MONOTONIC,0,&req,&rem) :
            syscall(SYS_nanosleep,&req,&rem);
        assert(r == -1 && errno == EINTR && !rem.tv_sec && rem.tv_nsec > 0 && rem.tv_nsec < 1000000000);
    }
    for (int restart=0; restart<2; restart++) {
        struct sigaction a = {.sa_handler=record,.sa_flags=restart ? SA_RESTART : 0};
        assert(!sigaction(SIGALRM,&a,NULL));
        int c = fork();
        assert(c >= 0);
        if (!c) {
            usleep(120000);
            _exit(42);
        }
        arm();
        int result = waitpid(c,&status,0);
        if (!restart) {
            assert(result == -1 && errno == EINTR);
            result = waitpid(c,&status,0);
        }
        assert(result == c && status == (42<<8));
    }
    arm();
    assert(ppoll(NULL,0,NULL,NULL) == -1 && errno == EINTR);
    puts("sigwaits ok");
}
