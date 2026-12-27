// A nested parent waits for one specific child and leaves another
// alive for init. Verify adoption before init collects its status.
#include <errno.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void)
{
    int s;
    pid_t p = fork();
    if (!p) {
        pid_t owner = getpid(), orphan = fork();
        if (!orphan) {
            for (int i = 0; i < 500 && getppid() == owner; i++)
                usleep(1000);
            _exit(getppid() == 1 ? 42 : 99);
        }
        pid_t q = fork();
        if (!q) _exit(getppid() == owner ? 7 : 8);
        if (q < 0 || orphan <= 1 || orphan > 255 || waitpid(q, &s, 0) != q
            || s != (7 << 8)) _exit(0);
        _exit(orphan);
    }
    if (p < 0 || waitpid(p, &s, 0) != p || !WIFEXITED(s)) return 1;
    int orphan = WEXITSTATUS(s);
    if (orphan <= 1 || waitpid(orphan, &s, 0) != orphan || s != (42 << 8)) return 2;
    if (wait(NULL) != -1 || errno != ECHILD) return 3;
    puts("tree ok");
}
