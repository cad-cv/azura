// Exercise libc termination and its exit status.
// main leaves buffered data to be flushed by exit.
#include <stdlib.h>
#include <stdio.h>
int main(void)
{
    setvbuf(stdout, NULL, _IOFBF, BUFSIZ);
    printf("exit three\n");
    exit(3);
}
