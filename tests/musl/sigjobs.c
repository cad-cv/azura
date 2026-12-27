// Script a foreground stop and interrupt, then orphan a stopped group.
// Check SIGCHLD metadata, continue status, group signals and leader hangup.
#define _GNU_SOURCE
#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

static volatile sig_atomic_t event, reason, hup, cont;
static void child(int sig, siginfo_t *i, void *ctx)
{
    (void)ctx;
    assert(sig == SIGCHLD);
    event = i->si_code;
    reason = i->si_status;
}

static void resume(int sig)
{
    if (sig == SIGHUP)
        hup++;
    if (sig == SIGCONT)
        cont++;
}

static void orphan(int leader)
{
    int parent = fork(), st;
    assert(parent >= 0);
    if (!parent) {
        if (leader)
            assert(setsid() > 0 && !ioctl(0,TIOCSCTTY,1));
        int c = fork();
        assert(c >= 0);
        if (!c) {
            if (!leader)
                assert(!setpgid(0,0));
            signal(SIGHUP,resume);
            signal(SIGCONT,resume);
            assert(!raise(SIGSTOP));
            assert(hup == 1 && cont == 1);
            _exit(37);
        }
        assert(waitpid(c,&st,WUNTRACED) == c && WSTOPSIG(st) == SIGSTOP);
        _exit(0);
    }
    assert(waitpid(parent,&st,0) == parent && !st);
    assert(wait(&st) > 0 && st == (37<<8));
}

int main(void)
{
    struct termios attr;
    assert(!tcgetattr(0,&attr));
    attr.c_lflag &= ~ECHO;
    assert(!tcsetattr(0,TCSANOW,&attr));
    struct sigaction a = {.sa_sigaction=child,.sa_flags=SA_SIGINFO|SA_RESTART};
    assert(!sigaction(SIGCHLD,&a,NULL));
    int p[2], st;
    assert(!pipe(p));
    int c = fork();
    assert(c >= 0);
    if (!c) {
        char b;
        assert(read(p[0],&b,1) == 1);
        read(0,&b,1);
        _exit(99);
    }
    assert(!setpgid(c,c) && !tcsetpgrp(0,c));
    assert(write(p[1],"x",1) == 1);
    while (syscall(10001,c) != 1)
        usleep(1000);
    assert(write(1,"stop?\n",6) == 6);
    assert(waitpid(c,&st,WUNTRACED) == c && st == ((SIGTSTP<<8)|127));
    assert(event == CLD_STOPPED && reason == SIGTSTP);
    assert(waitpid(c,&st,WUNTRACED|WNOHANG) == 0);
    assert(!kill(-c,SIGCONT));
    assert(waitpid(c,&st,WCONTINUED) == c && st == 0xffff);
    assert(event == CLD_CONTINUED && reason == SIGCONT);
    assert(write(1,"kill?\n",6) == 6);
    assert(waitpid(c,&st,0) == c && st == SIGINT);
    assert(event == CLD_KILLED && reason == SIGINT);
    assert(!tcsetpgrp(0,getpgrp()));
    assert(signal(SIGCHLD,SIG_DFL) != SIG_ERR);
    c = fork();
    assert(c >= 0);
    if (!c) {
        raise(SIGSTOP);
        _exit(88);
    }
    assert(waitpid(c,&st,WUNTRACED) == c && WSTOPSIG(st) == SIGSTOP);
    assert(!kill(-1,SIGKILL) && waitpid(c,&st,0) == c && st == SIGKILL);
    orphan(0);
    orphan(1);
    puts("sigjobs ok");
}
