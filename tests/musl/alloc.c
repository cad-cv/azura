// Exercise mallocng size classes and page-backed large allocations.
// Checks contents before freeing in a permuted order.
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
int main(void)
{
    unsigned char *p[256];
    for (int r = 0; r < 12; r++) {
        for (int i = 0; i < 256; i++) {
            size_t n = i*37+1;
            p[i] = malloc(n);
            if (!p[i]) return 1;
            memset(p[i], i, n);
        }
        for (int j = 0; j < 256; j++) {
            int i = (j*97)%256;
            if (p[i][0] != i || p[i][i*37] != i) return 2;
            free(p[i]);
        }
    }
    size_t n = 2*1024*1024;
    unsigned char *q = malloc(n);
    if (!q) return 3;
    memset(q, 0xab, n);
    if (q[n-1] != 0xab) return 4;
    free(q);
    q = calloc(n, 1);
    if (!q) return 5;
    for (size_t i = 0; i < n; i++)
        if (q[i]) return 6;
    free(q);
    puts("alloc ok");
}
