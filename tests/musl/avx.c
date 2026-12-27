// AVX state on x86_64: visible through CPUID and XCR0, private to each task
// through preemption, blocking calls, fork and threads, saved and restored by
// signal frames as Linux lays them out, and shown to tracers.
#define _GNU_SOURCE
#include <stdio.h>
#ifndef __x86_64__
int main(void) { puts("avx ok"); return 0; }
#else
#include <cpuid.h>
#include <elf.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("avx line %d errno %d\n", __LINE__, errno); fflush(stdout); return 1; } } while (0)
typedef struct { uint64_t v[16][4]; } regs;

static void fill(regs *r, uint64_t seed)
{
    for (int i = 0; i < 64; i++)
        r->v[i / 4][i % 4] = seed * 0x9e3779b97f4a7c15u + i;
}

#define EACH(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(15)
#define LOAD(n) "vmovdqu 32*" #n "(%[in]), %%ymm" #n "\n"
#define STORE(n) "vmovdqu %%ymm" #n ", 32*" #n "(%[out])\n"
#define CLOBBER "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", \
                "xmm12", "xmm13", "xmm14", "xmm15", "rcx", "r11", "memory", "cc"

// Load all registers, make a system call or spin, store them again.
static long across(const regs *in, regs *out, long nr, long a, long b, long c, long spin)
{
    asm volatile(EACH(LOAD)
                 "test %[spin], %[spin]\n jz 2f\n"
                 "1: dec %[spin]\n jnz 1b\n jmp 3f\n"
                 "2: syscall\n"
                 "3:\n" EACH(STORE) "vzeroupper\n"
                 : "+a"(nr), [spin] "+r"(spin) : [in] "r"(in), [out] "r"(out), "D"(a), "S"(b), "d"(c) : CLOBBER);
    return nr;
}

static int keeps(uint64_t seed, int rounds)
{
    regs in, out;
    for (int i = 0; i < rounds; i++) {
        fill(&in, seed + i);
        struct timespec ts = {0, 100000};
        long nr = i % 4 == 0 ? SYS_sched_yield : i % 4 == 1 ? SYS_getpid : SYS_nanosleep;
        across(&in, &out, nr, (long)&ts, 0, 0, i % 4 == 3 ? 3000000 : 0);
        if (memcmp(&in, &out, sizeof in))
            return 0;
    }
    return 1;
}

static void *thread(void *arg) { return (void *)(long)!keeps((long)arg * 1000, 60); }

static int tasks(void)
{
    pthread_t t[4];
    pid_t child[4];
    int status;
    for (long i = 0; i < 4; i++) {
        if (!(child[i] = fork()))
            _exit(!keeps(77000 + i * 1000, 60));
        CHECK(child[i] > 0 && !pthread_create(&t[i], NULL, thread, (void *)(i + 1)));
    }
    for (int i = 0; i < 4; i++) {
        void *bad;
        CHECK(waitpid(child[i], &status, 0) == child[i] && !status);
        CHECK(!pthread_join(t[i], &bad) && !bad);
    }
    // The child of a fork begins with the registers of its parent.
    regs in, out;
    fill(&in, 5);
    long pid = across(&in, &out, SYS_fork, 0, 0, 0, 0);
    if (!pid)
        _exit(memcmp(&in, &out, sizeof in) != 0);
    CHECK(pid > 0 && !memcmp(&in, &out, sizeof in));
    CHECK(waitpid(pid, &status, 0) == pid && !status);
    return 0;
}

static volatile int clean, marked, change;
static void handler(int sig, siginfo_t *info, void *context)
{
    (void)sig, (void)info;
    regs now;
    static const regs none;
    asm volatile(EACH(STORE) "vzeroupper\n" :: [out] "r"(&now) : CLOBBER);
    clean += !memcmp(&now, &none, sizeof now);
    ucontext_t *uc = context;
    unsigned char *fx = (void *)uc->uc_mcontext.fpregs;
    uint32_t magic[2], end, state;
    uint64_t parts;
    memcpy(magic, fx + 464, 8);
    memcpy(&parts, fx + 472, 8);
    memcpy(&state, fx + 480, 4);
    memcpy(&end, fx + state, 4);
    marked += (uc->uc_flags & 1) && magic[0] == 0x46505853 && magic[1] == state + 4 && parts == 7 && end == 0x46505845 &&
              (uintptr_t)fx % 64 == 0;
    if (change == 1)
        memset(fx + 576 + 16 * 3, 0xab, 16); // upper half of ymm3
    if (change == 2)
        memset(fx + 464, 0, 4); // an old program that only knows FXSAVE
    fill(&now, 99);
    asm volatile(EACH(LOAD) :: [in] "r"(&now) : CLOBBER);
}

static int signals(void)
{
    struct sigaction act = {.sa_sigaction = handler, .sa_flags = SA_SIGINFO};
    CHECK(!sigaction(SIGUSR1, &act, NULL));
    regs in, out;
    for (change = 0; change < 3; change++) {
        fill(&in, 1234 + change);
        CHECK(!across(&in, &out, SYS_kill, getpid(), SIGUSR1, 0, 0));
        CHECK(clean == change + 1 && marked == change + 1);
        if (change == 1)
            memset(&in.v[3][2], 0xab, 16);
        for (int i = 0; change == 2 && i < 16; i++)
            in.v[i][2] = in.v[i][3] = 0;
        CHECK(!memcmp(&in, &out, sizeof in));
    }
    return 0;
}

static int traced(void)
{
    regs in, out;
    int status;
    fill(&in, 4321);
    pid_t pid = fork();
    if (!pid) {
        ptrace(PTRACE_TRACEME, 0, 0, 0);
        across(&in, &out, SYS_kill, getpid(), SIGSTOP, 0, 0);
        memset(&in.v[7][2], 0x5c, 16);
        _exit(memcmp(&in, &out, sizeof in) != 0);
    }
    CHECK(waitpid(pid, &status, 0) == pid && WIFSTOPPED(status));
    static unsigned char state[4096];
    struct iovec v = {state, sizeof state};
    CHECK(!ptrace(PTRACE_GETREGSET, pid, NT_X86_XSTATE, &v) && v.iov_len == 832);
    for (int i = 0; i < 16; i++)
        CHECK(!memcmp(state + 160 + 16 * i, in.v[i], 16) && !memcmp(state + 576 + 16 * i, in.v[i] + 2, 16));
    memset(state + 576 + 16 * 7, 0x5c, 16);
    CHECK(!ptrace(PTRACE_SETREGSET, pid, NT_X86_XSTATE, &v));
    CHECK(!ptrace(PTRACE_CONT, pid, 0, 0) && waitpid(pid, &status, 0) == pid && !status);
    return 0;
}

int main(void)
{
    unsigned a, b, c, d, low, high;
    CHECK(__get_cpuid(1, &a, &b, &c, &d) && (c >> 27 & 1)); // OSXSAVE
    asm volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
    if (!(c >> 28 & 1)) {
        CHECK(low == 3);
        puts("avx ok"); // nothing to test on this CPU
        return 0;
    }
    CHECK(low == 7 && !high);
    CHECK(!tasks() && !signals() && !traced());
    puts("avx ok");
    return 0;
}
#endif
