// Compare arm64 kernel offsets with musl, then edit a live context.
// Checks alternate stack bounds, instruction skip and fault metadata.
#define _GNU_SOURCE
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <signal.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __x86_64__
_Static_assert(SYS_nanosleep==35 && SYS_getitimer==36 && SYS_setitimer==38 &&
    SYS_clock_nanosleep==230 && SYS_kill==62 && SYS_tkill==200 && SYS_tgkill==234 &&
    SYS_sigaltstack==131 && SYS_rt_sigsuspend==130 && SYS_rt_sigaction==13 &&
    SYS_rt_sigprocmask==14 && SYS_rt_sigpending==127 && SYS_rt_sigtimedwait==128 &&
    SYS_rt_sigqueueinfo==129 && SYS_rt_sigreturn==15, "musl syscall numbers");
_Static_assert(sizeof(siginfo_t)==128 && offsetof(ucontext_t, uc_mcontext)==40 &&
    offsetof(mcontext_t, fpregs)==184 && sizeof(mcontext_t)==256 &&
    offsetof(ucontext_t, uc_sigmask)==296, "musl signal offsets");
#else
_Static_assert(SYS_nanosleep==101 && SYS_getitimer==102 && SYS_setitimer==103 &&
    SYS_clock_nanosleep==115 && SYS_kill==129 && SYS_tkill==130 && SYS_tgkill==131 &&
    SYS_sigaltstack==132 && SYS_rt_sigsuspend==133 && SYS_rt_sigaction==134 &&
    SYS_rt_sigprocmask==135 && SYS_rt_sigpending==136 && SYS_rt_sigtimedwait==137 &&
    SYS_rt_sigqueueinfo==138 && SYS_rt_sigreturn==139, "musl syscall numbers");
_Static_assert(sizeof(siginfo_t)==128 && offsetof(ucontext_t, uc_mcontext)==176 &&
    offsetof(mcontext_t, __reserved)==288 && sizeof(mcontext_t)==4384, "musl signal offsets");
#endif
static char alt[16384];
static volatile uintptr_t address;
static volatile int hits;
#ifdef __x86_64__
// Changes EFLAGS.AC, below the red zone.
#define CHECK_ALIGNMENT(how) \
    asm volatile("lea -128(%%rsp),%%rsp; pushfq; " how ",(%%rsp); popfq; lea 128(%%rsp),%%rsp" ::: "cc", "memory")
static void fault(int sig, siginfo_t *i, void *ptr)
{
    CHECK_ALIGNMENT("andl $~0x40000"); // the handler inherits it, but libc was not built for it
    ucontext_t *u = ptr;
    greg_t *m = u->uc_mcontext.gregs;
    uint32_t *fp = (void *)u->uc_mcontext.fpregs;
    stack_t s;
    assert((uintptr_t)&s - (uintptr_t)alt < sizeof alt);
    assert(!sigaltstack(NULL, &s) && s.ss_flags == SS_ONSTACK);
    assert((char *)i == (char *)ptr + 304 && !((uintptr_t)ptr & 15));
    assert(!((uintptr_t)fp & 15) && (fp[0] & 0xffff) == 0x37f && fp[6] == 0x1f80);
    assert(m[REG_RIP] == m[REG_R10] && m[REG_RSP] == m[REG_R11] && m[REG_R9] == 42);
    if (sig == SIGSEGV) {
        assert(i->si_addr == (void *)address && (uintptr_t)m[REG_CR2] == address);
        assert(i->si_code == (address ? SEGV_ACCERR : SEGV_MAPERR));
        assert(m[REG_TRAPNO] == 14 && (m[REG_ERR] & ~1L) == 6);
    } else if (sig == SIGBUS) {
        assert(i->si_code == BUS_ADRALN && !i->si_addr); // #AC tells no address
        assert(m[REG_TRAPNO] == 17);
    } else {
        assert(sig == SIGILL && i->si_addr == (void *)m[REG_RIP]);
    }
    m[REG_R9] = 73;
    m[REG_RIP] = m[REG_R12];
    m[REG_EFL] = (m[REG_EFL] & ~0x40200) | 0x23000; // no interrupts, IOPL 3 and VM86
    m[REG_CSGSFS] = -1;
    hits++;
}
#define TRAP(ins) do { long result; \
    asm volatile("mov $42,%%r9d; lea 1f(%%rip),%%r10; lea 2f(%%rip),%%r12; mov %%rsp,%%r11; 1: " ins "; 2: mov %%r9,%0" \
        : "=r"(result) : "r"(address) : "r9","r10","r11","r12","cc","memory"); \
    assert(result == 73); } while (0)
#define STORE "mov %%r9,(%1)"
#define MISALIGNED "mov (%1),%%r9"
#define ILLEGAL "ud2"
#else
static void fault(int sig, siginfo_t *i, void *ptr)
{
    ucontext_t *u = ptr;
    mcontext_t *m = &u->uc_mcontext;
    uint32_t *fp = (void *)m->__reserved;
    stack_t s;
    assert((uintptr_t)&s - (uintptr_t)alt < sizeof alt);
    assert(!sigaltstack(NULL, &s) && s.ss_flags == SS_ONSTACK);
    assert((char *)ptr == (char *)i + 128 && !((uintptr_t)i & 15));
    assert(fp[0] == 0x46508001 && fp[1] == 0x210 && !fp[132] && !fp[133]);
    assert(m->pc == m->regs[10] && m->sp == m->regs[11] && m->regs[9] == 42);
    if (sig == SIGSEGV) {
        assert(i->si_addr == (void *)address && m->fault_address == address);
        assert(i->si_code == (address ? SEGV_ACCERR : SEGV_MAPERR));
    } else if (sig == SIGBUS) {
        assert(i->si_code == BUS_ADRALN && (uintptr_t)i->si_addr == address);
    } else {
        assert(sig == SIGILL && (uintptr_t)i->si_addr == m->pc);
    }
    m->regs[9] = 73;
    m->pc += 4;
    m->pstate |= 0x3cf;
    hits++;
}

#define TRAP(ins) do { long result; \
    asm volatile("mov x9,42; adr x10,1f; mov x11,sp; 1: " ins "; mov %0,x9" \
        : "=r"(result) : "r"(address) : "x9","x10","x11","memory"); \
    assert(result == 73); } while (0)

#define STORE "str x9,[%1]"
#define MISALIGNED "ldxr x9,[%1]"
#define ILLEGAL ".inst 0"
#endif

static void recurse(int n) { raise(n); }

// The raw call as glibc makes it: no SA_RESTORER, garbage in its place.
static void plain(int n) { hits += n == SIGUSR2; }

static void unaided(void)
{
    struct { void (*handler)(int); unsigned long flags; void *restorer; unsigned long mask; } k = {plain, 0, (void *)8, 0};
    int before = hits, st;
    assert(!syscall(SYS_rt_sigaction, SIGUSR2, &k, NULL, 8) && !raise(SIGUSR2) && hits == before + 1);
    pid_t c = fork();
    if (!c) {
        raise(SIGUSR2);
        _exit(hits != before + 2);
    }
    assert(waitpid(c, &st, 0) == c && !st);
    hits = before;
}

int main(void)
{
    unaided();
    stack_t s = {.ss_sp=alt, .ss_size=sizeof alt};
    assert(!sigaltstack(&s, NULL));
    struct sigaction a = {.sa_sigaction=fault, .sa_flags=SA_SIGINFO|SA_ONSTACK};
    assert(!sigaction(SIGSEGV, &a, NULL) && !sigaction(SIGILL, &a, NULL));
    TRAP(STORE);
    address = (uintptr_t)mmap(NULL,4096,PROT_READ,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    assert(address != (uintptr_t)MAP_FAILED);
    TRAP(STORE);
    assert(!sigaction(SIGBUS, &a, NULL));
    address++;
#ifdef __x86_64__
    CHECK_ALIGNMENT("orl $0x40000");
#endif
    TRAP(MISALIGNED);
    TRAP(ILLEGAL);
    assert(hits == 4 && !sigaltstack(NULL, &s) && !s.ss_flags);
    for (int j=0; j<2; j++) {
        int c = fork(), st;
        assert(c >= 0);
        if (!c) {
            if (j) {
                s.ss_sp = (void *)address;
                s.ss_size = 8192;
                assert(!sigaltstack(&s, NULL));
            }
            a.sa_handler = recurse;
            a.sa_flags = SA_ONSTACK|SA_NODEFER;
            assert(!sigaction(SIGUSR1, &a, NULL));
            raise(SIGUSR1);
            _exit(99);
        }
        assert(waitpid(c, &st, 0) == c && st == (SIGSEGV|128));
    }
    puts("sigframe ok");
}
