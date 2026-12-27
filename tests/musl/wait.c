// Check exit and fault status via wait4, including process group zero,
// WNOHANG on a live child and delayed collection of a zombie.
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void)
{
    int codes[] = {0, 1, 42, -1};
    for (int i = 0; i < 4; i++) {
        pid_t p = fork();
        if (!p) {
            if (codes[i] < 0) {
                volatile long addr = 0;
                *(volatile int *)addr = 1;
                _exit(99);
            }
            _exit(codes[i]);
        }
        int s = -1;
        if (p < 0 || wait4(0, &s, WUNTRACED, NULL) != p) return 1;
        if (s != (i == 3 ? (SIGSEGV | 128) : codes[i] << 8)) return 2;
    }
    pid_t p = fork();
    if (!p) {
        usleep(100000);
        _exit(42);
    }
    int s;
    if (p < 0 || waitpid(-1, &s, WNOHANG) != 0) return 3;
    usleep(200000);
    if (waitpid(p, &s, WNOHANG) != p || s != (42 << 8)) return 4;
    if (waitpid(p, &s, 0) != -1 || errno != ECHILD) return 5;
    puts("wait ok");
}
