// Check failed exec rollback, then replace a forked image and verify
// the child's new arguments and environment through its exit code.
#include <errno.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void)
{
    char *args[] = {"target", "two words", "", NULL}, *env[] = {"NEW=yes", NULL};
    if (execve("/missing", args, env) != -1 || errno != ENOENT) return 1;
    if (execve("/bad", args, env) != -1 || errno != ENOEXEC) return 2;
    pid_t p = fork();
    if (!p) {
        execve("/child", args, env);
        _exit(99);
    }
    int s;
    if (p < 0 || waitpid(p, &s, 0) != p || s != (42 << 8)) return 3;
    puts("exec ok");
}
