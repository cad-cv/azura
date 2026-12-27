// Exercise libc startup and line buffering.
#include <stdio.h>
int main(void)
{
    printf("hello %s\n", "world");
    puts("puts works");
}
