// Exercise serial readiness and blocking reads from main.
// Each host response follows a separate guest prompt.
#define _GNU_SOURCE
#include <poll.h>
#include <sys/select.h>
#include <unistd.h>
#include <stdio.h>

int main(void)
{
    struct pollfd fd = {0, POLLIN | POLLOUT, 0};
    if (ppoll(&fd, 1, &(struct timespec){0}, NULL) != 1 || fd.revents != POLLOUT)
        return 1;
    fd.events = POLLIN;
    write(1, "poll?\n", 6);
    if (ppoll(&fd, 1, NULL, NULL) != 1 || fd.revents != POLLIN)
        return 2;
    char c;
    if (read(0, &c, 1) != 1 || c != '\n')
        return 3;
    fd_set set;
    FD_ZERO(&set);
    FD_SET(0, &set);
    write(1, "select?\n", 8);
    if (pselect(1, &set, NULL, NULL, NULL, NULL) != 1 || !FD_ISSET(0, &set))
        return 4;
    if (read(0, &c, 1) != 1 || c != '\n')
        return 5;
    write(1, "read?\n", 6);
    if (read(0, &c, 1) != 1 || c != '\n')
        return 6;
    puts("serial ok");
}
