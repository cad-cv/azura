// Check shared writes and clear_child_tid are visible on return from
// clone, even when the child sleeps and fails an exec before exiting.
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static unsigned char stack[16384] __attribute__((aligned(16)));
static volatile int phase, tid = -1;

static int child(void *unused)
{
    (void)unused;
    tid = syscall(SYS_set_tid_address, &tid);
    if (tid != getpid()) return 1;
    char *args[] = {"missing", NULL};
    if (execve("/missing", args, args) != -1 || errno != ENOENT) return 2;
    usleep(20000);
    phase = 42;
    return 7;
}

int main(void)
{
    int s;
    pid_t p = clone(child, stack + sizeof stack, CLONE_VM | CLONE_VFORK | SIGCHLD, NULL);
    if (p <= 0 || phase != 42 || tid != 0) return 1;
    if (waitpid(p, &s, 0) != p || s != (7 << 8)) return 2;
    puts("vfork ok");
}
