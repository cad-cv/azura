// Hold 100 children without reaping, then fill all remaining slots in
// a second round. Ktest syscall 10000 samples the physical page allocator.
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void)
{
    long baseline = syscall(10000);
    if (baseline <= 0) return 1;
    pid_t ids[127];
    for (int count = 100; count <= 127; count += 27) {
        for (int i = 0; i < count; i++) {
            pid_t p = fork();
            if (!p) _exit(i);
            if (p < 0) return 2;
            ids[i] = p;
        }
        if (count == 127) {
            pid_t p = fork();
            if (!p) _exit(255);
            if (p != -1 || errno != EAGAIN) return 3;
        }
        for (int i = count - 1; i >= 0; i--) {
            int s;
            if (waitpid(ids[i], &s, 0) != ids[i] || s != (i << 8)) return 4;
        }
        if (wait(NULL) != -1 || errno != ECHILD || syscall(10000) != baseline)
            return 5;
    }
    puts("limit ok");
}
