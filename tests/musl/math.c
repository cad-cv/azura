// Check libc sorting, strings and floating-point math.
#include <stdlib.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
static int cmp(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}
int main(void)
{
    double a[] = {9, 0.25, -2, 3, 1};
    qsort(a, 5, sizeof *a, cmp);
    for (int i = 1; i < 5; i++)
        if (a[i] <= a[i-1]) return 1;
    char b[128];
    memset(b, 'x', sizeof b);
    strcpy(b+96, "math ok");
    memmove(b+1, b, 104);
    if (strcmp(b+97, "math ok") || strlen(b) != 104 ||
        sqrt(a[4]) != 3 || fabs(sin(a[1])*sin(a[1])+cos(a[1])*cos(a[1])-1) > 1e-12)
        return 2;
    puts(b+97);
}
