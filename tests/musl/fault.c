// An isolated permission abort must leave the kernel usable.
// main writes before and after protecting just the middle page.
#include <sys/mman.h>
#include <stdio.h>
int main(void)
{
    char *p = mmap(NULL, 12288, PROT_READ|PROT_WRITE, MAP_ANONYMOUS|MAP_PRIVATE, -1, 0);
    if (p == MAP_FAILED) return 1;
    p[4096] = 42;
    if (mprotect(p+4096, 4096, PROT_READ) || p[4096] != 42) return 2;
    p[0] = p[8192] = 1;
    puts("writing read-only page");
    fflush(stdout);
    *(volatile char *)(p+4096) = 0;
    return 3;
}
