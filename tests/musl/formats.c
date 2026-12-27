// Check variadic integer and floating-point arguments.
// main verifies snprintf before printing the same values.
#include <stdio.h>
#include <string.h>
#define FMT "%d %s %x %.3f %ld %lld"
#define VALUES -7, "musl", 0xbeef, 1.125, 5000000000L, -6000000000LL
int main(void)
{
    char buf[96];
    const char expected[] = "-7 musl beef 1.125 5000000000 -6000000000";
    if (snprintf(buf, sizeof buf, FMT, VALUES) != sizeof expected - 1 ||
        strcmp(buf, expected)) return 1;
    printf(FMT "\n", VALUES);
}
