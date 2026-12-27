// Cold user memory for processes: tids, signals, waiting, futexes, exec,
// ptrace and seccomp. Continues tests/musl/cold.h.
#pragma once
#include "cold.h"
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/user.h>
#include <elf.h>
#include <stddef.h>

static volatile sig_atomic_t hits, on_cold;
static char *alternate;
static void caught(int sig, siginfo_t *info, void *context)
{
    (void)context;
    char local;
    hits += sig == SIGUSR1 && info->si_signo == sig;
    on_cold = &local > alternate && &local < alternate + 8 * PAGE;
}
static void tick(int sig) { (void)sig; }

static void signals(void)
{
    stack_t *stack = pages(1), *old = pages(1);
    struct sigaction *act = pages(1);
    sigset_t *set = pages(1), *pending = pages(1);
    siginfo_t *info = pages(1);
    struct timespec *delay = pages(1), *rest = pages(1);
    alternate = pages(8);
    if (hot) {
        *stack = (stack_t){.ss_sp = alternate, .ss_size = 8 * PAGE};
        *act = (struct sigaction){.sa_sigaction = caught, .sa_flags = SA_SIGINFO | SA_ONSTACK};
        sigemptyset(set);
        sigaddset(set, SIGUSR2);
        delay->tv_nsec = 80000000;
        return;
    }
    assert(!sigaltstack(stack, old) && !sigaction(SIGUSR1, act, NULL));
    hits = 0;
    assert(!raise(SIGUSR1) && hits == 1 && on_cold); // the frame lands on cold pages
    assert(!sigprocmask(SIG_BLOCK, set, NULL) && !raise(SIGUSR2) && !raise(SIGUSR2));
    assert(!sigpending(pending) && sigismember(pending, SIGUSR2));
    assert(sigwaitinfo(set, info) == SIGUSR2 && info->si_pid == getpid());
    assert(sigtimedwait(set, info, &(struct timespec){0, 0}) == -1 && errno == EAGAIN);
    struct rlimit *new = pages(1), *was = pages(1), real;
    assert(!getrlimit(RLIMIT_CORE, &real) && !prlimit(0, RLIMIT_CORE, new, was) && was->rlim_cur == real.rlim_cur);
    assert(!getrlimit(RLIMIT_CORE, was) && was->rlim_cur == 0 && !setrlimit(RLIMIT_CORE, &real));
    signal(SIGALRM, tick);
    struct itimerval t = {.it_value = {0, 20000}};
    assert(!setitimer(ITIMER_REAL, &t, NULL) && nanosleep(delay, rest) == -1 && errno == EINTR);
    // The timer started first, by as long as the cold pages took.
    assert(rest->tv_nsec > 0 && rest->tv_nsec < 80000000);
    sigprocmask(SIG_UNBLOCK, set, NULL);
    stack_t off = {.ss_flags = SS_DISABLE};
    assert(!sigaltstack(&off, NULL));
}

struct robust { struct robust *next; long offset; struct robust *pending; };
struct lock { struct robust *next; unsigned word; };

static void children(bool shared)
{
    int *status = pages(1), *parent = pages(1), *pidfd = pages(1), *ctid = pages(1);
    struct rusage *use = pages(1);
    siginfo_t *info = pages(1);
    uint64_t *args = pages(1);
    unsigned *word = pages(1);
    struct robust *head = pages(1);
    struct lock *lock = pages(1);
    char *path = text(), **argv = pages(1), *arg = pages(1);
    struct timespec *limit = pages(1);
    if (hot) {
        memset(args, 0, PAGE);
        args[0] = 0x100000 | 0x1000 | 0x1000000 | (shared ? 0x200000 : 0); // tids, pidfd, CHILD_CLEARTID
        args[1] = (uintptr_t)pidfd;
        args[2] = (uintptr_t)ctid;
        args[3] = (uintptr_t)parent;
        args[4] = SIGCHLD;
        *word = 1;
        *ctid = 9;
        *head = (struct robust){(void *)&lock->next, offsetof(struct lock, word), NULL};
        lock->next = head;
        strcpy(path - 2, "/bin/true");
        strcpy(arg, "true");
        argv[0] = arg;
        limit->tv_nsec = 1000000;
        return;
    }
    int base = lowest();
    int pid = syscall(435, args, 88);
    if (!pid) {
        syscall(SYS_exit, 3);
    }
    assert(pid > 0 && *parent == pid && *pidfd == base && lowest() == base + 1);
    assert(syscall(SYS_wait4, pid, status, 0, use) == pid && WEXITSTATUS(*status) == 3);
    assert(!shared || !*ctid);
    assert(wait4(pid, status, 0, use) == -1 && errno == ECHILD);
    close(base);
    if ((pid = fork()) == 0)
        _exit(4);
    assert(!waitid(P_PID, pid, info, WEXITED) && info->si_status == 4 && info->si_pid == pid);
    assert(syscall(SYS_futex, word, 0, 1, limit, NULL, 0) == -1 && errno == ETIMEDOUT);
    if (shared) {
        if ((pid = fork()) == 0) {
            lock->word = (unsigned)getpid();
            // Drop the pages again, so that the exit itself finds them cold.
            syscall(SYS_set_robust_list, head, sizeof *head);
            madvise(head, PAGE, 21);
            madvise(lock, PAGE, 21);
            _exit(0);
        }
        assert(waitpid(pid, status, 0) == pid && *status == 0 && (lock->word & 0x40000000));
    }
    if ((pid = fork()) == 0) {
        execve(path - 2, argv, (char *[]){NULL});
        _exit(9);
    }
    assert(waitpid(pid, status, 0) == pid && *status == 0);
}

#define STOP(code) assert(waitpid(pid, &status, 0) == pid && WIFSTOPPED(status) && status >> 8 == (code))

// The tracee's buffers and the tracer's are cold. A replayed call must show
// exactly one entry and one exit stop.
static void traced(void)
{
    char *in = text(), *out = pages(1), *target = pages(1), *poke = pages(1), *local = pages(1), *file = pages(2);
    struct user_regs_struct *regs = pages(1);
    struct iovec *v = pages(1), *here = pages(1), *there = pages(1);
    if (hot) {
        strcpy(target, "remote text");
        strcpy(poke, "0123456789");
        *v = (struct iovec){regs, sizeof *regs};
        *here = (struct iovec){local, 11};
        *there = (struct iovec){target, 11};
        strcpy(file + PAGE - 4, "through mem");
        return;
    }
    int p[2], status;
    assert(!pipe(p));
    int pid = fork();
    if (!pid) {
        ptrace(PTRACE_TRACEME, 0, 0, 0);
        raise(SIGSTOP);
        if (write(p[1], in, 6) != 6 || read(p[0], out, 100) != 6 || memcmp(out, "abcdef", 6))
            _exit(1);
        _exit(memcmp(poke, "POKED!!!89", 10) ? 2 : 0);
    }
    STOP(SIGSTOP);
    assert(process_vm_readv(pid, here, 1, there, 1, 0) == 11 && !strcmp(local, "remote text"));
    errno = 0;
    assert(ptrace(PTRACE_PEEKDATA, pid, poke, 0) == 0x3736353433323130 && !errno);
    assert(!ptrace(PTRACE_POKEDATA, pid, poke, 0x21212144454b4f50));
    char name[40], back[12];
    snprintf(name, sizeof name, "/proc/%d/mem", pid);
    int fd = open(name, O_RDWR);
    assert(fd >= 0 && pread(fd, back, 11, (off_t)(uintptr_t)(file + PAGE - 4)) == 11 && !memcmp(back, "through mem", 11));
    close(fd);
    assert(!ptrace(PTRACE_SETOPTIONS, pid, 0, PTRACE_O_TRACESYSGOOD));
    int count[2] = {0, 0};
    for (;;) {
        assert(!ptrace(PTRACE_SYSCALL, pid, 0, 0) && waitpid(pid, &status, 0) == pid);
        if (WIFEXITED(status))
            break;
        assert(status >> 8 == (SIGTRAP | 0x80));
        assert(!ptrace(PTRACE_GETREGSET, pid, (void *)NT_PRSTATUS, v));
#ifdef __x86_64__
        long nr = regs->orig_rax;
#else
        long nr = regs->regs[8];
#endif
        count[0] += nr == SYS_write;
        count[1] += nr == SYS_read;
    }
    assert(count[0] == 2 && count[1] == 2 && !WEXITSTATUS(status));
    close(p[0]);
    close(p[1]);
}

struct insn { unsigned short code; unsigned char yes, no; unsigned k; };
struct program { unsigned short len; struct insn *code; };

// A filter that sends pipe reads to the tracer, loaded from cold
// memory. The event must come once although the read is replayed.
static void filtered(void)
{
    struct program *program = pages(1);
    struct insn *code = pages(1);
    char *in = text(), *out = pages(1);
    if (hot) {
        // Load the number, compare, return TRACE or ALLOW.
        struct insn f[] = {{0x20, 0, 0, 0}, {0x15, 0, 1, SYS_read}, {6, 0, 0, 0x7ff00005}, {6, 0, 0, 0x7fff0000}};
        memcpy(code, f, sizeof f);
        *program = (struct program){4, code};
        return;
    }
    int pid = fork(), status, events = 0;
    if (!pid) {
        int p[2];
        ptrace(PTRACE_TRACEME, 0, 0, 0);
        raise(SIGSTOP);
        if (pipe(p) || prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) || prctl(PR_SET_SECCOMP, 2, program))
            _exit(1);
        _exit(write(p[1], in, 6) != 6 || read(p[0], out, 9) != 6 || memcmp(out, "abcdef", 6) ? 2 : 0);
    }
    STOP(SIGSTOP);
    assert(!ptrace(PTRACE_SETOPTIONS, pid, 0, PTRACE_O_TRACESECCOMP));
    for (;;) {
        assert(!ptrace(PTRACE_CONT, pid, 0, 0) && waitpid(pid, &status, 0) == pid);
        if (WIFEXITED(status))
            break;
        assert(status >> 8 == (SIGTRAP | PTRACE_EVENT_SECCOMP << 8));
        events++;
    }
    assert(events == 1 && !WEXITSTATUS(status));
}

static void scenarios(bool shared)
{
    void (*const list[])(void) = {pipes, sockets, counters, files, rings, queues, signals, traced, filtered};
    for (unsigned i = 0; i < 10; i++) {
        next_page = COLD_BASE + i * 100 * PAGE;
        if (i < sizeof list / sizeof *list)
            list[i]();
        else
            children(shared);
    }
}
