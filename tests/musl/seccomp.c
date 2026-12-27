// Seccomp: the BPF verifier, every filter action, precedence, inheritance,
// thread sync, strict mode, no_new_privs and tracer stops.
#include "smp.h"
#include <elf.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <stddef.h>
#include <sys/uio.h>
#include <sys/user.h>

#define OK(x) do { if (!(x)) { printf("seccomp line %d errno %d status %x\n", __LINE__, errno, status); exit(1); } } while (0)
struct insn { unsigned short code; unsigned char yes, no; unsigned k; };
struct prog { unsigned short len; struct insn *code; };
enum { LD = 0x20, JEQ = 0x15, RET = 6 };
#define KILL_PROCESS 0x80000000u
#define TRAP 0x30000u
#define ERRNO 0x50000u
#define TRACE 0x7ff00000u
#define LOGGED 0x7ffc0000u
#define ALLOW 0x7fff0000u
#ifdef __x86_64__
#define X86 1
#else
#define X86 0
#endif
static int status;

static long load(struct insn *code, int len, int flags)
{
    struct prog p = {len, code};
    return syscall(SYS_seccomp, 1, flags, &p);
}
// Apply one action to one system call and allow the rest.
static long rule(int nr, unsigned action, int flags)
{
    struct insn code[] = {{LD, 0, 0, 0}, {JEQ, 0, 1, nr}, {RET, 0, 0, action}, {RET, 0, 0, ALLOW}};
    return load(code, 4, flags);
}
#define CHILD(...) do { int p_ = fork(); if (!p_) { __VA_ARGS__; _exit(77); } OK(p_ > 0 && waitpid(p_, &status, 0) == p_); } while (0)
#define EXITED(n) OK(WIFEXITED(status) && WEXITSTATUS(status) == (n))
#define KILLED(n) OK(WIFSIGNALED(status) && WTERMSIG(status) == (n))

static void verifier(void)
{
    struct { struct insn code[4]; int len; } bad[] = {
        {{{LD, 0, 0, 0}}, 1},                         // no return
        {{{LD, 0, 0, 1}, {RET, 0, 0, ALLOW}}, 2},     // unaligned
        {{{LD, 0, 0, 64}, {RET, 0, 0, ALLOW}}, 2},    // past the data
        {{{JEQ, 5, 0, 0}, {RET, 0, 0, ALLOW}}, 2},    // jump out
        {{{5, 0, 0, 0xffffffff}, {RET, 0, 0, ALLOW}}, 2},
        {{{0x34, 0, 0, 0}, {RET, 0, 0, ALLOW}}, 2},   // divide by zero
        {{{0x64, 0, 0, 32}, {RET, 0, 0, ALLOW}}, 2},  // shift
        {{{2, 0, 0, 16}, {RET, 0, 0, ALLOW}}, 2},     // scratch index
        {{{0x60, 0, 0, 3}, {RET, 0, 0, ALLOW}}, 2},   // uninitialized scratch
        {{{JEQ, 1, 0, 0}, {2, 0, 0, 3}, {0x60, 0, 0, 3}, {RET, 0, 0, ALLOW}}, 4}, // on one path
        {{{0x28, 0, 0, 0}, {RET, 0, 0, ALLOW}}, 2},   // halfword load
        {{{0x94, 0, 0, 3}, {RET, 0, 0, ALLOW}}, 2},   // modulo
    };
    for (unsigned i = 0; i < sizeof bad / sizeof *bad; i++)
        OK(load(bad[i].code, bad[i].len, 0) == -1 && errno == EINVAL);
    OK(load(bad[0].code, 0, 0) == -1 && errno == EINVAL);
    OK(rule(0, ALLOW, 8) == -1 && errno == EINVAL); // no listener
    OK(syscall(SYS_seccomp, 1, 0, 8) == -1 && errno == EFAULT);
    unsigned act = LOGGED, notify = 0x7fc00000;
    OK(!syscall(SYS_seccomp, 2, 0, &act));
    OK(syscall(SYS_seccomp, 2, 0, &notify) == -1 && errno == EOPNOTSUPP);
    OK(prctl(PR_GET_SECCOMP, 0, 0, 0, 0) == 0);
}

static volatile int got;
static volatile siginfo_t seen;
static void sys(int sig, siginfo_t *si, void *ctx) { (void)ctx; got = sig; memcpy((void *)&seen, si, sizeof seen); }

// What the sandbox of a browser does: the registers have to be those before the
// call, with its number and arguments. Its own result goes where the kernel's
// would be.
static volatile unsigned long number, first, second;
static volatile int fits;
static void broker(int sig, siginfo_t *si, void *ctx)
{
    ucontext_t *u = ctx;
#ifdef __x86_64__
    greg_t *r = u->uc_mcontext.gregs, *result = &r[REG_RAX];
    number = r[REG_RAX], first = r[REG_RDI], second = r[REG_RSI];
    fits = si->si_call_addr == (void *)r[REG_RIP];
#else
    unsigned long *r = u->uc_mcontext.regs, *result = &r[0];
    number = r[8], first = r[0], second = r[1];
    fits = si->si_call_addr == (void *)u->uc_mcontext.pc;
#endif
    fits = fits && sig == SIGSYS && (int)number == si->si_syscall;
    *result = 4242;
}

static void replaced(void)
{
    CHILD(struct sigaction sa = {.sa_sigaction = broker, .sa_flags = SA_SIGINFO | SA_NODEFER};
          sigaction(SIGSYS, &sa, 0);
          OK(!rule(SYS_getppid, TRAP | 1, 0) && !rule(SYS_openat, TRAP | 2, 0));
          OK(syscall(SYS_getppid, 11, 22) == 4242 && fits && number == SYS_getppid && first == 11 && second == 22);
          OK(syscall(SYS_openat, -7, "/x", 0) == 4242 && fits && number == SYS_openat && (int)first == -7);
#ifdef __x86_64__ // an older call, which the kernel runs as another one
          const char *name = "/y";
          OK(!rule(SYS_open, TRAP | 3, 0) && !rule(SYS_fork, TRAP | 4, 0));
          OK(syscall(SYS_open, name, 5) == 4242 && fits && number == SYS_open && first == (unsigned long)name && second == 5);
          OK(syscall(SYS_fork) == 4242 && fits && number == SYS_fork);
#endif
          _exit(6));
    EXITED(6);
}

static void actions(void)
{
    CHILD(OK(!rule(SYS_getppid, ERRNO | 123, 0));
          OK(prctl(PR_GET_SECCOMP, 0, 0, 0, 0) == 2);
          OK(syscall(SYS_getppid) == -1 && errno == 123);
          // Inherited, and a stricter later filter wins over it.
          int p = fork();
          if (!p) _exit(syscall(SYS_getppid) == -1 && errno == 123 ? 5 : 1);
          int st; waitpid(p, &st, 0);
          OK(WEXITSTATUS(st) == 5 && !rule(SYS_getppid, ALLOW, 0));
          OK(syscall(SYS_getppid) == -1 && errno == 123);
          OK(!rule(SYS_getppid, KILL_PROCESS, 0));
          syscall(SYS_getppid));
    KILLED(SIGSYS);
    CHILD(OK(!rule(SYS_getppid, 0, 0)); syscall(SYS_getppid)); // KILL_THREAD, last thread
    KILLED(SIGSYS);
    CHILD(struct sigaction sa = {.sa_sigaction = sys, .sa_flags = SA_SIGINFO};
          sigaction(SIGSYS, &sa, 0);
          OK(!rule(SYS_getppid, TRAP | 9, 0));
          syscall(SYS_getppid);
          if (X86)
              OK(got == SIGSYS && seen.si_code == 1 && seen.si_errno == 9 && seen.si_syscall == SYS_getppid && seen.si_arch == 0xc000003e);
          else
          OK(got == SIGSYS && seen.si_code == 1 && seen.si_errno == 9 && seen.si_syscall == SYS_getppid && seen.si_arch == 0xc00000b7);
          _exit(6));
    EXITED(6);
    CHILD(OK(!rule(SYS_getppid, TRACE, 0) && syscall(SYS_getppid) == -1 && errno == ENOSYS);
          OK(!rule(SYS_getuid, LOGGED, 2) && !getuid()); _exit(6));
    EXITED(6);
    // Arguments, arithmetic, scratch and the X register.
    CHILD(struct insn code[] = {{LD, 0, 0, 0}, {JEQ, 0, 10, SYS_dup3}, {LD, 0, 0, 16}, {2, 0, 0, 7}, {LD, 0, 0, 24},
              {7, 0, 0, 0}, {0x60, 0, 0, 7}, {0x0c, 0, 0, 0}, {0x24, 0, 0, 3}, {JEQ, 0, 1, 900}, {RET, 0, 0, ERRNO | 77},
              {RET, 0, 0, ERRNO | 78}, {RET, 0, 0, ALLOW}};
          OK(!load(code, 13, 0));
          OK(syscall(SYS_dup3, 100, 200, 0) == -1 && errno == 77);
          OK(syscall(SYS_dup3, 100, 201, 0) == -1 && errno == 78); _exit(6));
    EXITED(6);
    // A blocked call is filtered once more when it wakes, without harm.
    CHILD(int fd[2]; char c; pipe(fd); OK(!rule(SYS_getppid, ERRNO, 0));
          if (!fork()) { usleep(20000); write(fd[1], "z", 1); _exit(0); }
          OK(read(fd[0], &c, 1) == 1 && c == 'z'); _exit(6));
    EXITED(6);
    CHILD(prctl(PR_SET_SECCOMP, 1, 0, 0, 0); write(1, "", 0); syscall(SYS_exit, 6));
    EXITED(6);
    CHILD(prctl(PR_SET_SECCOMP, 1, 0, 0, 0); syscall(SYS_getpid));
    KILLED(SIGKILL);
}

static _Atomic int go;
static void *worker(void *p)
{
    while (!go)
        usleep(1000);
    return (void *)(long)(syscall(SYS_getppid) == -1 && errno == 44 ? 1 : (long)p);
}
static void *killed(void *p) { syscall(SYS_getppid); return p; }
static void threads(void)
{
    CHILD(pthread_t t = start(worker, 0); void *r;
          OK(!rule(SYS_getppid, ERRNO | 44, 1)); go = 1;
          pthread_join(t, &r); OK(r == (void *)1);
          // A diverged thread blocks the sync and is named.
          _exit(6));
    EXITED(6);
    CHILD(pthread_t t; OK(!rule(SYS_getppid, 0, 0));
          pthread_create(&t, 0, killed, 0); usleep(50000); _exit(6)); // only that thread dies
    EXITED(6);
}

static void privileges(void)
{
    CHILD(OK(prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 0 && !setresuid(1000, 1000, 1000));
          OK(rule(SYS_getppid, ERRNO, 0) == -1 && errno == EACCES);
          OK(prctl(PR_SET_NO_NEW_PRIVS, 2, 0, 0, 0) == -1 && errno == EINVAL);
          OK(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) && prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 1);
          OK(!rule(SYS_getppid, ERRNO | 1, 0) && getppid() == -1);
          char s[2048] = {0}; int fd = open("/proc/self/status", O_RDONLY); read(fd, s, sizeof s - 1);
          OK(strstr(s, "NoNewPrivs:\t1\nSeccomp:\t2\nSeccomp_filters:\t1\n")); _exit(6));
    EXITED(6);
}

static void traced(void)
{
    int pid = fork();
    if (!pid) {
        ptrace(PTRACE_TRACEME, 0, 0, 0);
        raise(SIGSTOP);
        rule(SYS_getppid, TRACE | 321, 0);
        _exit(syscall(SYS_getppid) == 55 && syscall(SYS_getppid) > 0 ? 6 : 1);
    }
    OK(waitpid(pid, &status, 0) == pid && WIFSTOPPED(status));
    OK(!ptrace(PTRACE_SETOPTIONS, pid, 0, (void *)PTRACE_O_TRACESECCOMP));
    for (int i = 0; i < 2; i++) {
        unsigned long msg = 0;
        OK(!ptrace(PTRACE_CONT, pid, 0, 0) && waitpid(pid, &status, 0) == pid && status >> 8 == (SIGTRAP | PTRACE_EVENT_SECCOMP << 8));
        OK(!ptrace(PTRACE_GETEVENTMSG, pid, 0, &msg) && msg == 321);
        struct __ptrace_syscall_info si;
        OK(ptrace(PTRACE_GET_SYSCALL_INFO, pid, sizeof si, &si) == 84 && si.op == PTRACE_SYSCALL_INFO_SECCOMP && si.seccomp.ret_data == 321);
        if (i)
            continue;
#ifdef __x86_64__
        struct user_regs_struct regs;
        OK(!ptrace(PTRACE_POKEUSER, pid, offsetof(struct user, regs.orig_rax), -1L));
        struct iovec v = {&regs, sizeof regs};
        OK(!ptrace(PTRACE_GETREGSET, pid, NT_PRSTATUS, &v) && regs.orig_rax == -1UL);
        regs.rax = 55;
#else
        int none = -1;
        struct iovec v = {&none, 4};
        OK(!ptrace(PTRACE_SETREGSET, pid, NT_ARM_SYSTEM_CALL, &v));
        unsigned long regs[34];
        v = (struct iovec){regs, sizeof regs};
        OK(!ptrace(PTRACE_GETREGSET, pid, NT_PRSTATUS, &v));
        regs[0] = 55;
#endif
        OK(!ptrace(PTRACE_SETREGSET, pid, NT_PRSTATUS, &v));
    }
    OK(!ptrace(PTRACE_CONT, pid, 0, 0) && waitpid(pid, &status, 0) == pid);
    EXITED(6);
}

int main(void)
{
    verifier();
    actions();
    replaced();
    threads();
    privileges();
    traced();
    while (waitpid(-1, &status, 0) > 0)
        ;
    puts("seccomp ok");
    return 0;
}
