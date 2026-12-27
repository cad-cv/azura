// Ptrace stops as strace and gdb use them: syscall stops, signals, stepping,
// events, seized group stops, restarts, breakpoints, exits and tracer death.
#include "smp.h"
#include <elf.h>
#include <poll.h>
#include <sys/ptrace.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <stddef.h>

#define OK(x) do { if (!(x)) { printf("ptrace line %d errno %d status %x\n", __LINE__, errno, status); exit(1); } } while (0)
static int status;
static long trace(int request, int pid, long addr, void *data) { return syscall(SYS_ptrace, request, pid, addr, data); }
static int next(int pid) { errno = 0; return waitpid(pid, &status, __WALL); }
static int stopped(int pid, int sig) { return next(pid) == pid && WIFSTOPPED(status) && status >> 8 == sig; }
static struct user_regs_struct get(int pid)
{
    struct user_regs_struct r;
    struct iovec v = {&r, sizeof r};
    OK(!trace(PTRACE_GETREGSET, pid, NT_PRSTATUS, &v) && v.iov_len == sizeof r);
    return r;
}
static void set(int pid, struct user_regs_struct *r)
{
    struct iovec v = {r, sizeof *r};
    OK(!trace(PTRACE_SETREGSET, pid, NT_PRSTATUS, &v));
}
static struct __ptrace_syscall_info info(int pid)
{
    struct __ptrace_syscall_info i = {0};
    OK(trace(PTRACE_GET_SYSCALL_INFO, pid, sizeof i, &i) >= 24);
    return i;
}
static int child(void (*fn)(void))
{
    int pid = fork();
    if (!pid) {
        if (trace(PTRACE_TRACEME, 0, 0, 0))
            _exit(99);
        raise(SIGSTOP);
        fn();
        _exit(7);
    }
    OK(pid > 0 && stopped(pid, SIGSTOP));
    return pid;
}
// Run to the next system call stop, passing nothing on.
static void to_call(int pid) { OK(!trace(PTRACE_SYSCALL, pid, 0, 0) && stopped(pid, SIGTRAP | 0x80)); }

static volatile int handled;
static volatile long cell = 0x1122334455667788;
static void handler(int sig) { handled += sig; }

static void calls_child(void)
{
    int p[2];
    if (syscall(SYS_getppid) != 1234 || syscall(SYS_getuid) != -EPERM * 0 - 1 || errno != EPERM)
        _exit(1);
    pipe(p);
    write(p[1], "x", 1);
}
static void calls(void)
{
    int pid = child(calls_child);
    OK(!trace(PTRACE_SETOPTIONS, pid, 0, (void *)PTRACE_O_TRACESYSGOOD));
    int nr = 0;
    do {
        to_call(pid);
        struct __ptrace_syscall_info i = info(pid);
#ifdef __x86_64__
        OK(i.op == PTRACE_SYSCALL_INFO_ENTRY && i.arch == 0xc000003e);
#else
        OK(i.op == PTRACE_SYSCALL_INFO_ENTRY && i.arch == 0xc00000b7);
#endif
        struct user_regs_struct r = get(pid);
#ifdef __x86_64__
        OK(r.rax == -38UL && r.orig_rax == i.entry.nr && i.instruction_pointer == r.rip);
        long word = 0;
        OK(!trace(PTRACE_PEEKUSER, pid, offsetof(struct user, regs.orig_rax), &word) && word == (long)i.entry.nr);
        nr = word;
        if (nr == SYS_getuid) // cancel it, then choose the result
            OK(!trace(PTRACE_POKEUSER, pid, offsetof(struct user, regs.orig_rax), (void *)-1L));
#else
        OK(r.regs[7] == 0 && r.regs[8] == i.entry.nr && i.instruction_pointer == r.pc);
        struct iovec v = {&nr, sizeof nr};
        OK(!trace(PTRACE_GETREGSET, pid, NT_ARM_SYSTEM_CALL, &v) && nr == (int)i.entry.nr);
        if (nr == SYS_getuid) { // cancel it, then choose the result
            int none = -1;
            v.iov_base = &none;
            OK(!trace(PTRACE_SETREGSET, pid, NT_ARM_SYSTEM_CALL, &v));
        }
#endif
        to_call(pid);
        i = info(pid);
        OK(i.op == PTRACE_SYSCALL_INFO_EXIT);
        r = get(pid);
#ifdef __x86_64__
        OK(r.orig_rax == (nr == SYS_getuid ? -1UL : (unsigned long)nr) && (long)r.rax != -38 + (nr == SYS_getuid));
#else
        OK(r.regs[7] == 1);
#endif
        if (nr == SYS_getppid) {
#ifdef __x86_64__
            OK((int)r.rax == getpid());
            r.rax = 1234;
#else
            OK((int)r.regs[0] == getpid());
            r.regs[0] = 1234;
#endif
            set(pid, &r);
        }
        if (nr == SYS_getuid) {
#ifdef __x86_64__
            r.rax = -EPERM;
#else
            r.regs[0] = -EPERM;
#endif
            set(pid, &r);
        }
        if (nr == SYS_pipe2)
            OK(!i.exit.is_error);
    } while (nr != SYS_write);
    OK(!trace(PTRACE_CONT, pid, 0, 0) && next(pid) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 7);
}

static void signals_child(void)
{
    signal(SIGUSR1, handler);
    signal(SIGUSR2, handler);
    raise(SIGUSR1); // suppressed
    raise(SIGUSR1); // replaced by SIGUSR2
    raise(SIGCHLD); // ignored by default, still reported
    _exit(handled == SIGUSR2 ? 8 : 1);
}
static void signals(void)
{
    int pid = child(signals_child);
    siginfo_t si;
    OK(!trace(PTRACE_CONT, pid, 0, 0) && stopped(pid, SIGUSR1));
    OK(!trace(PTRACE_GETSIGINFO, pid, 0, &si) && si.si_signo == SIGUSR1 && si.si_code == SI_TKILL);
    char path[64], line[256] = {0};
    snprintf(path, sizeof path, "/proc/%d/stat", pid);
    int fd = open(path, O_RDONLY);
    OK(read(fd, line, sizeof line - 1) > 0 && strstr(line, ") t "));
    close(fd);
    OK(!trace(PTRACE_CONT, pid, 0, 0) && stopped(pid, SIGUSR1));
    OK(!trace(PTRACE_CONT, pid, 0, (void *)SIGUSR2) && stopped(pid, SIGCHLD));
    OK(!trace(PTRACE_CONT, pid, 0, 0) && next(pid) == pid && WEXITSTATUS(status) == 8);
}

#ifdef __x86_64__
static const int lengths[] = {1, 1, 5, 2, 1};
static void step_child(void)
{
    asm volatile("int3\n nop\n nop\n mov $39, %%eax\n syscall\n nop\n nop" ::: "rax", "rcx", "r11");
    cell = 5;
}
#else
static void step_child(void)
{
    asm volatile("brk #0\n nop\n nop\n mov x8, #172\n svc #0\n nop\n nop" ::: "x0", "x8");
    cell = 5;
}
#endif
static void stepping(void)
{
    int pid = child(step_child);
    siginfo_t si;
    OK(!trace(PTRACE_CONT, pid, 0, 0) && stopped(pid, SIGTRAP));
#ifdef __x86_64__
    OK(!trace(PTRACE_GETSIGINFO, pid, 0, &si) && si.si_code == SI_KERNEL); // and the counter is past INT3
    struct user_regs_struct r = get(pid);
    for (int i = 1; i <= 5; i++) { // over the system call too
        OK(!trace(PTRACE_SINGLESTEP, pid, 0, 0) && stopped(pid, SIGTRAP));
        OK(!trace(PTRACE_GETSIGINFO, pid, 0, &si) && si.si_code == TRAP_TRACE);
        OK(get(pid).rip == (r.rip += lengths[i - 1]));
    }
    OK((int)get(pid).rax == pid);
    long word = 1;
    OK(!trace(PTRACE_PEEKUSER, pid, offsetof(struct user, u_debugreg[7]), &word) && !word);
    OK(!trace(PTRACE_POKEUSER, pid, offsetof(struct user, u_debugreg[0]), (void *)&cell));
    OK(!trace(PTRACE_POKEUSER, pid, offsetof(struct user, u_debugreg[7]), (void *)(1L | 1 << 16 | 2 << 18))); // 8 bytes, store
    OK(!trace(PTRACE_CONT, pid, 0, 0) && stopped(pid, SIGTRAP));
    OK(!trace(PTRACE_GETSIGINFO, pid, 0, &si) && si.si_code == 4 && (unsigned long)si.si_addr == get(pid).rip);
    OK(!trace(PTRACE_PEEKUSER, pid, offsetof(struct user, u_debugreg[6]), &word) && (word & 15) == 1);
    OK(!trace(PTRACE_PEEKDATA, pid, (long)&cell, &word) && word == 5);
    OK(!trace(PTRACE_POKEUSER, pid, offsetof(struct user, u_debugreg[7]), 0));
#else
    OK(!trace(PTRACE_GETSIGINFO, pid, 0, &si) && si.si_code == TRAP_BRKPT);
    struct user_regs_struct r = get(pid);
    OK((unsigned long)si.si_addr == r.pc);
    r.pc += 4;
    set(pid, &r);
    for (int i = 1; i <= 5; i++) { // over the SVC too
        OK(!trace(PTRACE_SINGLESTEP, pid, 0, 0) && stopped(pid, SIGTRAP));
        OK(!trace(PTRACE_GETSIGINFO, pid, 0, &si) && si.si_code == TRAP_TRACE);
        OK(get(pid).pc == r.pc + i * 4);
    }
    OK((int)get(pid).regs[0] == pid);
    struct { unsigned info, pad; struct { unsigned long addr; unsigned ctrl, pad; } regs[16]; } hw = {0};
    struct iovec v = {&hw, sizeof hw};
    OK(!trace(PTRACE_GETREGSET, pid, NT_ARM_HW_WATCH, &v) && (hw.info & 255) >= 2);
    hw.regs[0].addr = (long)&cell;
    hw.regs[0].ctrl = 255 << 5 | 2 << 3 | 1; // 8 bytes, store
    v.iov_len = 24;
    OK(!trace(PTRACE_SETREGSET, pid, NT_ARM_HW_WATCH, &v));
    OK(!trace(PTRACE_CONT, pid, 0, 0) && stopped(pid, SIGTRAP));
    OK(!trace(PTRACE_GETSIGINFO, pid, 0, &si) && si.si_code == 4 && si.si_addr == (void *)&cell);
    hw.regs[0].ctrl = 0;
    OK(!trace(PTRACE_SETREGSET, pid, NT_ARM_HW_WATCH, &v));
#endif
    OK(!trace(PTRACE_CONT, pid, 0, 0) && next(pid) == pid && WEXITSTATUS(status) == 7);
}

__attribute__((noinline)) static void landmark(void) { asm volatile("nop"); }
static void memory_child(void)
{
    landmark();
    _exit(cell == 42 ? 9 : 1);
}
static void memory(void)
{
    int pid = child(memory_child);
    long word = 0, saved = 0, at = (long)landmark & ~7;
    OK(!trace(PTRACE_PEEKDATA, pid, (long)&cell, &word) && word == cell);
    OK(!trace(PTRACE_POKEDATA, pid, (long)&cell, (void *)42) && cell != 42);
    OK(trace(PTRACE_PEEKDATA, pid, 8, &word) == -1 && errno == EIO);
    // A breakpoint in read-only text must stay private to the tracee.
    OK(!trace(PTRACE_PEEKTEXT, pid, at, &saved) && saved == *(long *)at);
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/mem", pid);
#ifdef __x86_64__
    int fd = open(path, O_RDWR), brk = 0xcc;
    OK(fd >= 0 && pwrite(fd, &brk, 1, (long)landmark) == 1 && pread(fd, &word, 1, (long)landmark) == 1 && (word & 255) == brk);
    landmark();
    OK(!trace(PTRACE_CONT, pid, 0, 0) && stopped(pid, SIGTRAP) && get(pid).rip == (unsigned long)landmark + 1);
    struct user_regs_struct back = get(pid);
    back.rip--;
    set(pid, &back);
#else
    int fd = open(path, O_RDWR), brk = 0xd4200000;
    OK(fd >= 0 && pwrite(fd, &brk, 4, (long)landmark) == 4 && pread(fd, &word, 4, (long)landmark) == 4 && (int)word == brk);
    landmark();
    OK(!trace(PTRACE_CONT, pid, 0, 0) && stopped(pid, SIGTRAP) && get(pid).pc == (unsigned long)landmark);
#endif
    OK(!trace(PTRACE_POKETEXT, pid, at, (void *)saved));
    long copy = 0;
    struct iovec l = {&copy, 8}, r = {(void *)&cell, 8};
    OK(process_vm_readv(pid, &l, 1, &r, 1, 0) == 8 && copy == 42);
    r.iov_base = landmark;
    OK(process_vm_writev(pid, &l, 1, &r, 1, 0) == -1 && errno == EFAULT);
    close(fd);
    OK(!trace(PTRACE_CONT, pid, 0, 0) && next(pid) == pid && WEXITSTATUS(status) == 9);
}

static void *thread(void *p) { return p; }
static void events_child(void)
{
    int st;
    if (!fork())
        _exit(3);
    wait(&st);
    if (!vfork())
        _exit(4);
    wait(&st);
    join(start(thread, 0));
    execl("/bin/child", "child", "exit", NULL);
    _exit(1);
}
static void events(void)
{
    int pid = child(events_child), seen = 0, exits = 0;
    long opt = PTRACE_O_TRACEFORK | PTRACE_O_TRACEVFORK | PTRACE_O_TRACECLONE | PTRACE_O_TRACEEXEC |
        PTRACE_O_TRACEVFORKDONE | PTRACE_O_TRACEEXIT;
    OK(!trace(PTRACE_SETOPTIONS, pid, 0, (void *)opt) && !trace(PTRACE_CONT, pid, 0, 0));
    for (;;) {
        int who = next(-1);
        OK(who > 0);
        if (!WIFSTOPPED(status)) {
            if (who == pid)
                break;
            exits++;
            continue;
        }
        int event = status >> 16, sig = 0;
        unsigned long msg = 0;
        if (event) {
            OK(WSTOPSIG(status) == SIGTRAP && !trace(PTRACE_GETEVENTMSG, who, 0, &msg));
            seen |= 1 << event;
            OK(event == PTRACE_EVENT_EXIT || event == PTRACE_EVENT_EXEC ? who > 0 : msg > (unsigned)pid);
        } else if (WSTOPSIG(status) != SIGSTOP)
            sig = WSTOPSIG(status);
        OK(!trace(PTRACE_CONT, who, 0, (void *)(long)sig));
    }
    OK(seen == 0x7e && exits == 3);
}

static void sleep_child(void)
{
    struct timespec ts = {0, 300000000}, rem = {9, 9};
    double from = now();
    if (nanosleep(&ts, &rem) || now() - from < 0.29 || now() - from > 3)
        _exit(1);
    int p[2];
    char c;
    pipe(p);
    if (!fork()) {
        usleep(200000);
        write(p[1], "y", 1);
        _exit(0);
    }
    if (read(p[0], &c, 1) != 1 || c != 'y')
        _exit(2);
    struct pollfd f = {p[0], POLLIN, 0};
    from = now();
    if (poll(&f, 1, 200) || now() - from > 3)
        _exit(3);
    _exit(10);
}
static void seized(void)
{
    int pid = fork();
    if (!pid)
        sleep_child();
    OK(!trace(PTRACE_SEIZE, pid, 0, (void *)PTRACE_O_TRACESYSGOOD));
    OK(trace(PTRACE_SEIZE, pid, 0, 0) == -1 && errno == EPERM);
    // Interrupted calls must finish as if nothing had happened.
    int traps = 0;
    for (;;) {
        usleep(15000);
        int r = trace(PTRACE_INTERRUPT, pid, 0, 0);
        if (next(pid) != pid || !WIFSTOPPED(status))
            break;
        if (status >> 8 == SIGCHLD) { // the trap follows once this one is passed on
            OK(!trace(PTRACE_CONT, pid, 0, (void *)SIGCHLD) && next(pid) == pid);
        }
        OK(!r && status >> 8 == (SIGTRAP | PTRACE_EVENT_STOP << 8));
        traps++;
        OK(!trace(PTRACE_CONT, pid, 0, 0));
    }
    OK(WIFEXITED(status) && WEXITSTATUS(status) == 10 && traps > 5);
}

static void group(void)
{
    int pid = fork();
    if (!pid)
        for (;;)
            pause();
    OK(!trace(PTRACE_SEIZE, pid, 0, 0) && !kill(pid, SIGSTOP) && stopped(pid, SIGSTOP));
    OK(!trace(PTRACE_CONT, pid, 0, (void *)SIGSTOP) && stopped(pid, SIGSTOP | PTRACE_EVENT_STOP << 8));
    OK(!trace(PTRACE_LISTEN, pid, 0, 0) && !waitpid(pid, &status, WNOHANG | __WALL));
    OK(!kill(pid, SIGCONT) && stopped(pid, SIGTRAP | PTRACE_EVENT_STOP << 8));
    OK(!trace(PTRACE_CONT, pid, 0, 0) && stopped(pid, SIGCONT));
    // SIGCONT between the group stop and LISTEN must not get lost.
    OK(!trace(PTRACE_CONT, pid, 0, 0) && !kill(pid, SIGSTOP) && stopped(pid, SIGSTOP));
    OK(!trace(PTRACE_CONT, pid, 0, (void *)SIGSTOP) && stopped(pid, SIGSTOP | PTRACE_EVENT_STOP << 8));
    OK(!kill(pid, SIGCONT) && !trace(PTRACE_LISTEN, pid, 0, 0) && stopped(pid, SIGTRAP | PTRACE_EVENT_STOP << 8));
    OK(!trace(PTRACE_CONT, pid, 0, 0) && stopped(pid, SIGCONT));
    OK(!trace(PTRACE_DETACH, pid, 0, 0) && trace(PTRACE_CONT, pid, 0, 0) == -1 && errno == ESRCH);
    // ATTACH stops with SIGSTOP. A killed tracee dies from any stop.
    OK(!trace(PTRACE_ATTACH, pid, 0, 0) && stopped(pid, SIGSTOP) && !kill(pid, SIGKILL));
    OK(next(pid) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
}

static void orphan(void)
{
    // The parent learns of the exit only after the foreign tracer collected it.
    int go[2], ready[2], st;
    char c;
    pipe(go);
    pipe(ready);
    int pid = fork();
    if (!pid) {
        read(go[0], &c, 1);
        _exit(11);
    }
    int tracer = fork();
    if (!tracer) {
        if (trace(PTRACE_SEIZE, pid, 0, (void *)PTRACE_O_EXITKILL))
            _exit(1);
        write(ready[1], "r", 1);
        siginfo_t si;
        waitid(P_PID, pid, &si, WEXITED | WNOWAIT);
        usleep(100000);
        _exit(waitpid(pid, &st, 0) == pid && WEXITSTATUS(st) == 11 ? 0 : 2);
    }
    read(ready[0], &c, 1);
    write(go[1], "g", 1);
    usleep(50000);
    OK(!waitpid(pid, &status, WNOHANG));
    OK(waitpid(tracer, &status, 0) == tracer && !status);
    OK(waitpid(pid, &status, 0) == pid && WEXITSTATUS(status) == 11);
    // EXITKILL takes the tracee down with its tracer.
    pid = fork();
    if (!pid)
        for (;;)
            pause();
    if (!(tracer = fork()))
        _exit(!!trace(PTRACE_SEIZE, pid, 0, (void *)PTRACE_O_EXITKILL));
    OK(waitpid(tracer, &status, 0) == tracer && !status);
    OK(waitpid(pid, &status, 0) == pid && WTERMSIG(status) == SIGKILL);
}

int main(void)
{
    calls();
    signals();
    stepping();
    memory();
    events();
    seized();
    group();
    orphan();
    OK(waitpid(-1, &status, __WALL) > 0 && !status); // PID 1 adopted the sleeper's helper
    OK(waitpid(-1, &status, __WALL) == -1 && errno == ECHILD);
    puts("ptrace ok");
    return 0;
}
