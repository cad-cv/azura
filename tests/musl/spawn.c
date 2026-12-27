// Exercise musl's real vfork spawn path, including its errno pipe,
// followed by system's shell invocation and status conversion.
#include <spawn.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>

int main(void)
{
    char *args[] = {"target", "two words", "", NULL}, *env[] = {"NEW=yes", NULL};
    pid_t p;
    int s;
    if (posix_spawn(&p, "/child", NULL, NULL, args, env)) return 1;
    if (waitpid(p, &s, 0) != p || s != (42 << 8)) return 2;
    if (posix_spawn(&p, "/missing", NULL, NULL, args, env) != ENOENT) return 3;
    if (system("exit 23") != (23 << 8)) return 4;
    if (system("true") || system("false") != (1 << 8)) return 5;
    puts("spawn ok");
}
