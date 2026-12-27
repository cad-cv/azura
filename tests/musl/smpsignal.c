// rev-task: signals, group stops, ptrace and group exit against processes that
// fork, exec, wait, create threads and use futexes on all cores. Nobody may
// sleep for ever and every end has the right status.
#include "smp.h"
#include <sys/ptrace.h>
#include <sys/time.h>
#define FAMILIES 12
static atomic_int *beat;
static unsigned seed;
static unsigned rnd(unsigned n) { seed = seed * 1103515245u + 12345u; return (seed >> 16) % n; }
static void fail(const char *what, long a, long b)
{
    printf("WRONG %s %ld 0x%lx errno %d\n", what, a, b, errno);
    fflush(stdout);
    _exit(1);
}
static void *shorty(void *arg) { return arg; }
struct pair { atomic_int word; };
static void *partner(void *arg)
{
    struct pair *p = arg;
    for (;;) {
        while (p->word != 1)
            syscall(SYS_futex, &p->word, 128, 0, NULL, NULL, 0);
        p->word = 0;
        syscall(SYS_futex, &p->word, 129, 1, NULL, NULL, 0);
    }
}
static void *creator(void *arg)
{
    for (;;) {
        pthread_t t;
        if (!pthread_create(&t, NULL, shorty, arg))
            pthread_join(t, NULL);
    }
}
static void many(int leave)
{
    static struct pair p[2];
    pthread_t t;
    for (int i = 0; i < 2; i++)
        while (pthread_create(&t, NULL, partner, &p[i]))
            usleep(1000);
    for (int i = 0; i < 2; i++)
        pthread_create(&t, NULL, creator, NULL);
    for (int n = 0; !leave || n < leave; n++)
        for (int i = 0; i < 2; i++) {
            p[i].word = 1;
            syscall(SYS_futex, &p[i].word, 129, 1, NULL, NULL, 0);
            while (p[i].word)
                syscall(SYS_futex, &p[i].word, 128, 1, NULL, NULL, 0);
        }
    _exit(5);
}
static void family(void)
{
    for (int i = 0;; i++) {
        int status;
        pid_t c = i & 1 ? vfork() : fork();
        if (!c) {
            if (i & 2)
                execl("/bin/smpsignal", "child", (char *)0);
            _exit(7);
        }
        if (c < 0) { // no slot, others leave zombies for a moment
            usleep(1000);
            continue;
        }
        pid_t got;
        while ((got = waitpid(c, &status, 0)) < 0 && errno == EINTR) {}
        if (got != c || !WIFEXITED(status) || WEXITSTATUS(status) != 7)
            fail("grandchild", got, status);
    }
}
static atomic_int rings;
static void ring(int s) { (void)s; rings++; }
static void alarmed(void)
{
    struct sigaction act = {.sa_handler = ring, .sa_flags = SA_RESTART};
    sigaction(SIGALRM, &act, NULL);
    struct itimerval it = {{0, 300}, {0, 300}};
    setitimer(ITIMER_REAL, &it, NULL);
    for (int i = 0; i < 30; i++) {
        int status;
        pid_t c = fork();
        if (!c) {
            if (i & 1)
                execl("/bin/smpsignal", "child", (char *)0);
            _exit(7);
        }
        if (c < 0) {
            usleep(1000);
            continue;
        }
        pid_t got = waitpid(c, &status, 0);
        if (got != c || status != 7 << 8)
            fail("restarted wait4", got, status);
        pthread_t t;
        int err = pthread_create(&t, NULL, shorty, &t);
        if (err != EAGAIN && (err || pthread_join(t, NULL)))
            fail("thread", i, err);
    }
    // The mask changes while the signal comes.
    sigset_t set, old;
    sigemptyset(&set);
    sigaddset(&set, SIGALRM);
    for (int i = 0; i < 3000; i++) {
        sigprocmask(SIG_BLOCK, &set, &old);
        int was = rings;
        for (volatile int k = 0; k < 50; k++) {}
        if (was != rings)
            fail("handler while blocked", was, rings);
        sigprocmask(SIG_SETMASK, &old, NULL);
    }
    int was = rings;
    for (double end = now() + 2; was == rings;)
        if (now() > end)
            fail("no more alarms", was, 0);
    _exit(6);
}
static pid_t end(pid_t c, int want, const char *what)
{
    int status;
    pid_t got = waitpid(c, &status, 0);
    if (got != c || status != want)
        fail(what, got, status);
    return got;
}
static void parent(int self, int rounds)
{
    seed = self * 7919 + 1;
    for (int i = 0; i < rounds; i++) {
        int kind = (self + i) % 6, status;
        beat[self]++;
        pid_t c;
        while ((c = fork()) < 0)
            usleep(1000);
        if (!c) {
            setpgid(0, 0);
            if (kind == 0)
                many(0);
            if (kind == 4)
                many(20);
            if (kind == 5)
                alarmed();
            family();
        }
        if (kind == 4) {
            end(c, 5 << 8, "exit_group");
            continue;
        }
        if (kind == 5) {
            end(c, 6 << 8, "alarms");
            continue;
        }
        usleep(rnd(3000));
        if (kind == 2)
            for (int n = 0; n < 5; n++) {
                kill(c, SIGSTOP);
                if (waitpid(c, &status, WUNTRACED) != c || !WIFSTOPPED(status))
                    fail("stop", c, status);
                kill(c, SIGCONT);
                usleep(rnd(500));
            }
        if (kind == 3)
            for (int n = 0; n < 5; n++) {
                if (ptrace(PTRACE_ATTACH, c, 0, 0))
                    fail("attach", c, 0);
                while (waitpid(c, &status, 0) == c && WIFSTOPPED(status) && WSTOPSIG(status) != SIGSTOP)
                    ptrace(PTRACE_CONT, c, 0, WSTOPSIG(status)); // SIGCHLD comes first
                if (!WIFSTOPPED(status))
                    fail("trace stop", c, status);
                if (ptrace(PTRACE_DETACH, c, 0, 0))
                    fail("detach", c, 0);
                usleep(rnd(500));
            }
        int sig = kind & 1 ? SIGTERM : SIGKILL;
        kill(c, sig);
        end(c, sig, "killed");
        kill(-c, SIGKILL); // what it left behind
    }
    _exit(0);
}
int main(int argc, char **argv)
{
    if (argc == 1 && !strcmp(argv[0], "child"))
        _exit(7);
    printf("cpus=%d\n", cpus());
    fflush(stdout);
    beat = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    pid_t pid[FAMILIES];
    int rounds = cpus() > 1 ? 300 : 12, left = FAMILIES, bad = 0;
    for (int i = 0; i < FAMILIES; i++)
        if (!(pid[i] = fork()))
            parent(i, rounds);
    double last = now();
    long sum = 0;
    while (left) {
        int status;
        pid_t got = waitpid(-1, &status, WNOHANG);
        for (int i = 0; got > 0 && i < FAMILIES; i++)
            if (got == pid[i])
                left--, bad += !!status;
        if (got > 0)
            continue;
        usleep(20000);
        long all = 0;
        for (int i = 0; i < FAMILIES; i++)
            all += beat[i];
        if (all != sum || left == 0)
            sum = all, last = now();
        if (now() - last > 12) {
            for (int i = 0; i < FAMILIES; i++)
                printf("%d:%d ", pid[i], beat[i]);
            printf("STUCK\n");
            fflush(stdout);
            for (;;)
                pause(); // the watchdog shows who sleeps
        }
    }
    while (waitpid(-1, NULL, 0) > 0) {}
    if (!bad)
        puts("smpsignal ok");
    return bad;
}
