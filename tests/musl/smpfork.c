// Processes that start, end and are waited for on all cores at once, under a
// share of the kernel lock (kernel/fork_fast.c, exit_fast.c, exec_fast.c):
// memory, descriptors, status, SIGCHLD, numbers and pages have to add up.
#include "smp.h"
#include <sys/resource.h>
#include <sys/stat.h>

#define FUTEX_WAIT_PRIVATE 128
#define FUTEX_WAKE_PRIVATE 129
#define FAMILIES 16
#define KINDS 8
static volatile int cell[1024] __attribute__((aligned(4096)));
static struct shared { atomic_int children, mask, early; atomic_uint seen[4096]; } *shared;

static int reap(pid_t pid)
{
    int status;
    int got = waitpid(pid, &status, 0);
    if (got != pid || !WIFEXITED(status))
        printf("process %d waited for %d, got %d status %x errno %d\n", getpid(), pid, got, status, errno), fflush(stdout);
    assert(got == pid && WIFEXITED(status));
    return WEXITSTATUS(status);
}

// Copies of memory are private on both sides, the number is right.
static void copies(int self, int rounds)
{
    for (int i = 0; i < rounds; i++) {
        cell[self] = i;
        pid_t pid = fork();
        assert(pid >= 0);
        if (!pid) {
            if (cell[self] != i || syscall(SYS_gettid) != getpid())
                _exit(99);
            cell[self] = ~i;
            shared->children++;
            _exit(i & 63);
        }
        cell[self] = i;
        assert(reap(pid) == (i & 63) && cell[self] == i);
    }
}

// Several at a time, collected in any order.
static void crowd(int self, int rounds)
{
    (void)self;
    for (int i = 0; i < rounds / 4; i++) {
        pid_t pid[4];
        int left = 0, status;
        for (int k = 0; k < 4; k++) {
            assert((pid[k] = fork()) >= 0);
            if (!pid[k]) {
                shared->children++;
                _exit(k + 1);
            }
        }
        struct rusage use;
        for (pid_t got; (got = wait4(-1, &status, i & 1 ? WNOHANG : 0, i & 2 ? &use : NULL)) >= 0;) {
            if (!got)
                continue;
            int k = 0;
            while (k < 4 && pid[k] != got)
                k++;
            assert(k < 4 && WEXITSTATUS(status) == k + 1);
            pid[k] = 0;
            left++;
        }
        assert(errno == ECHILD && left == 4);
    }
}

// The parent sleeps until the child gives its memory back.
static void loans(int self, int rounds)
{
    for (int i = 0; i < rounds; i++) {
        cell[self] = 0;
        pid_t pid = vfork();
        assert(pid >= 0);
        if (!pid) {
            cell[self] = i + 1;
            shared->children++;
            if (i & 1)
                _exit(7);
            execl("/bin/smpfork", "child", (char *)0);
            _exit(98);
        }
        assert(cell[self] == i + 1);
        assert(reap(pid) == 7);
    }
}

// A blocked SIGCHLD is pending once wait4 has seen the end, and carries the
// number of the only child. One that nobody blocks leaves no trace.
static void announced(int self, int rounds)
{
    (void)self;
    sigset_t set, old, now;
    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    for (int i = 0; i < rounds; i++) {
        int early = i & 1; // blocked before or while the child ends
        if (early)
            sigprocmask(SIG_BLOCK, &set, &old);
        pid_t pid = fork();
        assert(pid >= 0);
        if (!pid) {
            shared->children++;
            _exit(3);
        }
        if (!early)
            sigprocmask(SIG_BLOCK, &set, &old);
        int alive = !waitpid(pid, NULL, WNOHANG);
        if (alive)
            assert(reap(pid) == 3);
        if (alive || early) {
            assert(!sigpending(&now) && sigismember(&now, SIGCHLD));
            siginfo_t info;
            assert(sigwaitinfo(&set, &info) == SIGCHLD && info.si_pid == pid && info.si_status == 3 && info.si_code == CLD_EXITED);
        } else {
            struct timespec none = {0};
            sigtimedwait(&set, NULL, &none);
        }
        sigprocmask(SIG_SETMASK, &old, NULL);
    }
}

// Descriptors are counted: after the last child is gone the pipe ends.
static void pipes(int self, int rounds)
{
    (void)self;
    for (int i = 0; i < rounds / 4; i++) {
        int p[2];
        char c;
        assert(!pipe(p));
        for (int k = 0; k < 3; k++) {
            pid_t pid = fork();
            assert(pid >= 0);
            if (!pid) {
                shared->children++;
                if (k == 1)
                    execl("/bin/smpfork", "child", (char *)0);
                _exit(7);
            }
        }
        close(p[1]);
        assert(!read(p[0], &c, 1));
        close(p[0]);
        for (int k = 0, status; k < 3; k++)
            assert(wait(&status) > 0 && WEXITSTATUS(status) == 7);
    }
}

// Two processes never have the same number at the same time.
static void numbers(int self, int rounds)
{
    (void)self;
    for (int i = 0; i < rounds; i++) {
        pid_t pid = fork();
        assert(pid >= 0);
        if (!pid) {
            atomic_uint *at = &shared->seen[getpid() % 4096];
            unsigned was = 0;
            if (!atomic_compare_exchange_strong(at, &was, getpid()) && was == (unsigned)getpid())
                _exit(97);
            sched_yield();
            if (was == 0)
                *at = 0;
            shared->children++;
            _exit(0);
        }
        assert(!reap(pid));
    }
}

// What a program finds: its arguments, no handlers, the mask, what is ignored
// and only the descriptors that stay.
static int fresh(int argc, char **argv)
{
    struct sigaction act;
    sigset_t mask;
    char want[16];
    int n = atoi(argv[1]);
    if (argc != n + 4 || !getenv("SMP") || strcmp(getenv("SMP"), argv[1]))
        return 80;
    for (int i = 0; i < n; i++) {
        snprintf(want, sizeof want, "a%d", i * n);
        if (strcmp(argv[4 + i], want))
            return 81;
    }
    if (sigaction(SIGUSR1, NULL, &act) || act.sa_handler != SIG_DFL || sigaction(SIGUSR2, NULL, &act) || act.sa_handler != SIG_IGN)
        return 82;
    if (sigprocmask(0, NULL, &mask) || !sigismember(&mask, SIGHUP) || sigismember(&mask, SIGTERM))
        return 83;
    if (fcntl(atoi(argv[2]), F_GETFD) != -1 || fcntl(atoi(argv[3]), F_GETFD) != 0)
        return 84;
    return 7;
}

static void nothing(int sig) { (void)sig; }

static void programs(int self, int rounds)
{
    signal(SIGUSR1, nothing);
    signal(SIGUSR2, SIG_IGN);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGHUP);
    assert(!sigprocmask(SIG_BLOCK, &set, NULL));
    int stay = open("/bin/smpfork", O_RDONLY), gone = open("/bin/smpfork", O_RDONLY | O_CLOEXEC);
    assert(stay >= 0 && gone >= 0);
    for (int i = 0; i < rounds / 2; i++) {
        char text[40][16], *argv[48], env[16], *envp[] = {env, NULL};
        int n = (i * 7 + self) % 40;
        snprintf(env, sizeof env, "SMP=%d", n);
        argv[0] = "fresh";
        argv[1] = env + 4;
        snprintf(text[39], 16, "%d", gone);
        argv[2] = text[39];
        char last[16];
        snprintf(last, sizeof last, "%d", stay);
        argv[3] = last;
        for (int k = 0; k < n; k++) {
            snprintf(text[k], 16, "a%d", k * n);
            argv[4 + k] = text[k];
        }
        argv[4 + n] = NULL;
        pid_t pid = i & 1 ? vfork() : fork();
        assert(pid >= 0);
        if (!pid) {
            execve("/bin/smpfork", argv, envp);
            _exit(98);
        }
        int code = reap(pid);
        if (code != 7)
            printf("program with %d arguments: %d\n", n, code), fflush(stdout);
        assert(code == 7);
    }
}

struct turn { atomic_int word; int sum; };
static void *player(void *arg)
{
    struct turn *t = arg;
    for (int i = 0; i < 20; i++) {
        while (t->word != 1)
            syscall(SYS_futex, &t->word, FUTEX_WAIT_PRIVATE, 0, NULL, NULL, 0);
        t->sum += i;
        t->word = 0;
        syscall(SYS_futex, &t->word, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
    }
    return (void *)(long)t->sum;
}

// Threads that come and go, and play ping-pong meanwhile.
static void threads(int self, int rounds)
{
    (void)self;
    for (int i = 0; i < rounds / 4; i++) {
        struct turn t[3] = {0};
        pthread_t id[3];
        for (int k = 0; k < 3; k++)
            assert(!pthread_create(&id[k], NULL, player, &t[k]));
        for (int n = 0; n < 20; n++)
            for (int k = 0; k < 3; k++) {
                t[k].word = 1;
                syscall(SYS_futex, &t[k].word, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
                while (t[k].word != 0)
                    syscall(SYS_futex, &t[k].word, FUTEX_WAIT_PRIVATE, 1, NULL, NULL, 0);
            }
        for (int k = 0; k < 3; k++) {
            void *sum;
            assert(!pthread_join(id[k], &sum) && (long)sum == 190);
        }
    }
}

int main(int argc, char **argv)
{
    if (argc > 3 && !strcmp(argv[0], "fresh"))
        _exit(fresh(argc, argv));
    if (argc == 1 && !strcmp(argv[0], "child"))
        _exit(7);
    static void (*const kinds[])(int, int) = {copies, crowd, loans, announced, pipes, numbers, programs, threads};
    int rounds = cpus() > 1 ? 400 : 60;
    printf("cpus=%d\n", cpus());
    fflush(stdout);
    shared = mmap(NULL, sizeof *shared, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(shared != MAP_FAILED);
    long before = 0;
    for (int again = 0; again < 3; again++) { // the first one warms up
        pid_t pid[FAMILIES];
        for (int i = 0; i < FAMILIES; i++) {
            assert((pid[i] = fork()) >= 0);
            if (!pid[i]) {
                kinds[i % KINDS](i, rounds);
                _exit(0);
            }
        }
        for (int i = 0; i < FAMILIES; i++)
            assert(!reap(pid[i]));
        assert(waitpid(-1, NULL, 0) == -1 && errno == ECHILD);
        if (!again)
            before = pages();
    }
    assert(shared->children == 3 * 2 * (4 * rounds + rounds / 4 * 4 + rounds / 4 * 3));
    // Every CPU keeps some small blocks of the heap, so a few spans may differ.
    long lost = before - pages();
    if (lost > 24)
        printf("%ld pages lost\n", lost);
    assert(lost <= 24);
    puts("smpfork ok");
    return 0;
}
