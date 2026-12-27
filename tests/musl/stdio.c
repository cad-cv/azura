// Exercise both console descriptors via libc streams.
#include <stdio.h>
int main(void)
{
    if (fwrite("stdout\n", 1, 7, stdout) != 7 || fflush(stdout)) return 1;
    return fputs("stderr\n", stderr) < 0;
}
