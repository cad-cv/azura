// Validate both fork returns, identity, private memory, TLS and mask.
// Raw clone also covers Linux CHILD_SETTID and unsupported flag rejection.
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile int value = 17;
static __thread volatile int local = 31;

int main(void)
{
    int parent = getpid(), s;
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    if (sigprocmask(SIG_BLOCK, &set, NULL)) return 1;
    pid_t p = fork();
    if (!p) {
        if (getppid() != parent || getpid() == parent || syscall(SYS_gettid) != getpid()
            || value != 17 || local != 31 || sigprocmask(SIG_BLOCK, NULL, &set)
            || !sigismember(&set, SIGUSR1)) _exit(2);
        value = local = 9;
        write(1, "fork child\n", 11);
        _exit(0);
    }
    if (p <= 0 || waitpid(p, &s, 0) != p || s || value != 17 || local != 31) return 3;
    puts("fork parent");
    int tid = -1;
    p = syscall(SYS_clone, SIGCHLD | CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID,
#ifdef __x86_64__
                0, 0, &tid, 0); // this machine has the thread pointer last
#else
                0, 0, 0, &tid);
#endif
    if (!p) _exit(tid != getpid());
    if (p < 0 || waitpid(p, &s, 0) != p || s || tid != -1) return 4;
    if (syscall(SYS_clone, SIGCHLD | CLONE_VM, 0, 0, 0, 0) != -1 || errno != EINVAL)
        return 5;
    // Keep a nonzero vector live across SVC without a libc call boundary.
#ifdef __x86_64__
    long ret;
    unsigned long lane;
    asm volatile("pcmpeqd %%xmm9, %%xmm9\n psrlw $15, %%xmm9\n packuswb %%xmm9, %%xmm9\n"
                 "movdqa %%xmm9, %%xmm10\n psllw $4, %%xmm9\n por %%xmm10, %%xmm9\n" // 0x11 in each byte
                 "xor %%edx, %%edx\n xor %%r10d, %%r10d\n xor %%r8d, %%r8d\n syscall\n"
                 "pshufd $0xee, %%xmm9, %%xmm9\n movq %%xmm9, %1"
                 : "=a"(ret), "=r"(lane) : "a"(SYS_clone), "D"(SIGCHLD), "S"(0)
                 : "rdx", "r10", "r8", "rcx", "r11", "xmm9", "xmm10", "memory");
    lane = lane / 0x11 * 0x5a;
#else
    register long ret asm("x0") = SIGCHLD;
    register long nr asm("x8") = SYS_clone;
    unsigned long lane;
    asm volatile("movi v16.16b, #0x5a\n mov x1, xzr\n svc #0\n umov %1, v16.d[1]"
                 : "+r"(ret), "=r"(lane) : "r"(nr) : "x1", "v16", "memory");
#endif
    if (!ret) _exit(lane != 0x5a5a5a5a5a5a5a5aUL);
    if (ret < 0 || lane != 0x5a5a5a5a5a5a5a5aUL ||
        waitpid(ret, &s, 0) != ret || s) return 7;
    if (wait(NULL) != -1 || errno != ECHILD) return 6;
}
