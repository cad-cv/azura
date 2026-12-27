// clone3 layout and flags, pidfds from every source, waitid and
// process descriptors across exit, reaping and permission checks.
#include "smp.h"
#include <poll.h>
#include <sys/epoll.h>
#include <sys/stat.h>

#define OK(x) do { if (!(x)) { printf("pidfd line %d errno %d status %x\n", __LINE__, errno, status); exit(1); } } while (0)
struct args { unsigned long flags, pidfd, child_tid, parent_tid, signal, stack, stack_size, tls, set_tid, set_tid_size, cgroup, extra; };
static int status;
static long clone3(struct args *a, size_t n) { return syscall(SYS_clone3, a, n); }
static int ready(int fd) { struct pollfd p = {fd, POLLIN, 0}; return poll(&p, 1, 0) == 1 ? p.revents : 0; }

static void noop(int sig) { (void)sig; }
static void creation(void)
{
    struct args a = {.signal = SIGCHLD};
    OK(clone3(&a, 56) == -1 && errno == EINVAL);
    OK(clone3(&a, 5000) == -1 && errno == E2BIG);
    OK(clone3((void *)8, 88) == -1 && errno == EFAULT);
    a.extra = 1;
    OK(clone3(&a, sizeof a) == -1 && errno == E2BIG);
    a.extra = 0;
    a.flags = SIGCHLD;
    OK(clone3(&a, 88) == -1 && errno == EINVAL);
    a.flags = CLONE_NEWPID | CLONE_THREAD | CLONE_SIGHAND | CLONE_VM;
    OK(clone3(&a, 88) == -1 && errno == EINVAL);
    a.flags = 0;
    a.stack = 4096;
    OK(clone3(&a, 88) == -1 && errno == EINVAL);
    int fd = -1, tid = 0, mine = 0, want = 5000;
    signal(SIGUSR1, SIG_IGN);
    signal(SIGUSR2, noop);
    a = (struct args){.flags = CLONE_PIDFD | CLONE_PARENT_SETTID | CLONE_CHILD_SETTID | 0x100000000, .pidfd = (long)&fd,
                      .parent_tid = (long)&tid, .child_tid = (long)&mine, .signal = SIGCHLD, .set_tid = (long)&want, .set_tid_size = 1};
    int pid = clone3(&a, sizeof a);
    if (!pid) {
        struct sigaction one, two;
        sigaction(SIGUSR1, 0, &one);
        sigaction(SIGUSR2, 0, &two);
        _exit(mine == getpid() && mine == 5000 && one.sa_handler == SIG_IGN && two.sa_handler == SIG_DFL &&
              fcntl(fd, F_GETFD) == -1 ? 12 : 1);
    }
    OK(pid == 5000 && tid == 5000 && fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC);
    siginfo_t si = {0};
    OK(!waitid(P_PIDFD, fd, &si, WEXITED | WNOWAIT));
    OK(si.si_pid == pid && si.si_code == CLD_EXITED && si.si_status == 12 && si.si_signo == SIGCHLD);
    want = 5000;
    OK(clone3(&a, sizeof a) == -1 && errno == EEXIST);
    OK(ready(fd) == POLLIN && waitpid(pid, &status, 0) == pid && WEXITSTATUS(status) == 12);
    OK(ready(fd) & POLLIN);
    OK(syscall(SYS_pidfd_send_signal, fd, 0, 0, 0) == -1 && errno == ESRCH);
    // The number may come back, the old descriptor must not follow it.
    int old = fd;
    a.flags &= ~0x100000000UL;
    pid = clone3(&a, sizeof a);
    if (!pid)
        for (;;)
            pause();
    OK(pid == 5000 && syscall(SYS_pidfd_send_signal, old, SIGKILL, 0, 0) == -1 && errno == ESRCH);
    OK(!syscall(SYS_pidfd_send_signal, fd, SIGKILL, 0, 0));
    OK(waitpid(pid, &status, 0) == pid && WTERMSIG(status) == SIGKILL);
    close(old);
    close(fd);
    // No exit signal: only __WALL or __WCLONE finds it.
    a = (struct args){0};
    pid = clone3(&a, 88);
    if (!pid)
        _exit(2);
    OK(waitpid(pid, &status, 0) == -1 && errno == ECHILD && waitpid(pid, &status, __WCLONE) == pid);
    pid = fork();
    OK(pid != 5001);
    if (!pid)
        _exit(0);
    OK(waitpid(pid, &status, 0) == pid);
}

static void descriptors(void)
{
    int p[2], hold[2];
    char c, link[64] = {0}, path[64];
    pipe(p);
    pipe(hold);
    int pid = fork();
    if (!pid) {
        read(hold[0], &c, 1);
        _exit(3);
    }
    int fd = syscall(SYS_pidfd_open, pid, O_NONBLOCK);
    OK(fd >= 0 && !ready(fd));
    OK(syscall(SYS_pidfd_open, pid, 1) == -1 && errno == EINVAL && syscall(SYS_pidfd_open, 99999, 0) == -1 && errno == ESRCH);
    snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
    OK(readlink(path, link, sizeof link) > 0 && !strcmp(link, "anon_inode:[pidfd]"));
    struct stat st;
    OK(!fstat(fd, &st) && read(fd, &c, 1) == -1 && errno == EINVAL);
    siginfo_t si = {0};
    OK(waitid(P_PIDFD, fd, &si, WEXITED) == -1 && errno == EAGAIN);
    OK(!waitid(P_PID, pid, &si, WEXITED | WNOHANG) && !si.si_pid);
    // Take its copy of the write end, which shares the description.
    int stolen = syscall(SYS_pidfd_getfd, fd, p[1], 0);
    OK(stolen >= 0 && write(stolen, "q", 1) == 1 && read(p[0], &c, 1) == 1 && c == 'q');
    OK(syscall(SYS_pidfd_getfd, fd, 900, 0) == -1 && errno == EBADF);
    int ep = epoll_create1(0);
    struct epoll_event e = {.events = EPOLLIN, .data.fd = fd};
    OK(!epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e) && !epoll_wait(ep, &e, 1, 0));
    if (!fork()) {
        setresgid(1000, 1000, 1000);
        setresuid(1000, 1000, 1000);
        if (syscall(SYS_pidfd_send_signal, fd, 0, 0, 0) != -1 || errno != EPERM ||
            syscall(SYS_pidfd_getfd, fd, 0, 0) != -1 || errno != EPERM)
            _exit(1);
        usleep(30000);
        write(hold[1], "x", 1);
        _exit(0);
    }
    OK(epoll_wait(ep, &e, 1, 5000) == 1 && e.events == EPOLLIN);
    OK(!waitid(P_ALL, 0, &si, WEXITED) && !waitid(P_ALL, 0, &si, WEXITED));
    OK(waitid(P_ALL, 0, &si, WEXITED) == -1 && errno == ECHILD);
    close(ep);
    close(fd);
}

static void waiting(void)
{
    siginfo_t si = {0};
    OK(waitid(P_ALL, 0, &si, 0) == -1 && errno == EINVAL);
    int pid = fork();
    if (!pid)
        for (;;)
            pause();
    kill(pid, SIGSTOP);
    OK(!waitid(P_PID, pid, &si, WSTOPPED) && si.si_code == CLD_STOPPED && si.si_status == SIGSTOP);
    kill(pid, SIGCONT);
    OK(!waitid(P_PID, pid, &si, WCONTINUED) && si.si_code == CLD_CONTINUED && si.si_status == SIGCONT);
    kill(pid, SIGSEGV);
    OK(!waitid(P_PGID, 0, &si, WEXITED) && si.si_pid == pid && si.si_code == CLD_DUMPED && si.si_status == SIGSEGV);
}

int main(void)
{
    creation();
    descriptors();
    waiting();
    puts("pidfd ok");
    return 0;
}
