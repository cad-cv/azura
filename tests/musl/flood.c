// main delays a raw reader while the host fills the input ring,
// then returns the full pattern for byte-exact output verification.
#define _GNU_SOURCE
#include <unistd.h>
#include <termios.h>
#include <stdio.h>

int main(void)
{
    struct termios a;
    if (tcgetattr(0, &a))
        return 1;
    cfmakeraw(&a);
    if (tcsetattr(0, TCSANOW, &a))
        return 2;
    write(1, "flood?\n", 7);
    usleep(200000);
    char data[10240];
    for (int i = 0; i < 10240;) {
        int n = read(0, data+i, 32);
        if (n < 1)
            return 3;
        for (int j = 0; j < n; j++, i++)
            if (data[i] != 'A' + i%26)
                return 4;
        usleep(1000);
    }
    if (write(1, data, sizeof data) != sizeof data)
        return 5;
    puts("\nflood ok");
}
