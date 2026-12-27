// Guest probes for the console shutdown suite. Exercise reboot validation,
// fatal address reporting, a bounded probe burst and a stopped writer.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/klog.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "stop")) {
        assert(signal(SIGTERM, SIG_IGN) != SIG_ERR);
        int fd = open("/held", O_CREAT | O_WRONLY, 0600);
        assert(fd >= 0 && write(fd, "x", 1) == 1 && !unlink("/held"));
        puts("writer ready");
        fflush(stdout);
        raise(SIGSTOP);
        return 1;
    }
    unsigned m = 0xfee1dead, n = 672274793;
    assert(syscall(SYS_reboot, 0, n, 0, 0) == -1 && errno == EINVAL);
    assert(syscall(SYS_reboot, m, 0, 0, 0) == -1 && errno == EINVAL);
    assert(syscall(SYS_reboot, m, n, 123, 0) == -1 && errno == EINVAL);
    assert(!syscall(SYS_reboot, m, n, 0x89abcdef, 0));
    assert(!syscall(SYS_reboot, m, 537993216, 0, 0));
    assert(klogctl(8, NULL, 0) == -1 && errno == EINVAL);
    assert(klogctl(8, NULL, 9) == -1 && errno == EINVAL);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        *(volatile int *)0x1234 = 1;
        _exit(1);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFSIGNALED(status) &&
           WTERMSIG(status) == SIGSEGV);
    for (int i = 0; i < 10000; i++)
        assert(syscall(9999) == -1 && errno == ENOSYS);
    printf("probes passed child=%d\n", child);
}
