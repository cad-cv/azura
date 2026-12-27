// Steal the controlling tty into a fresh session. Checks that
// leader exit wakes a blocked poll and detaches existing descriptions.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <termios.h>
#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)

int main(void)
{
    int f = open("/dev/tty", O_RDWR), p[2], s;
    CHECK(f >= 0 && !pipe(p));
    int c = fork();
    CHECK(c >= 0);
    if (!c) {
        CHECK(setsid() == getpid() && !ioctl(0, TIOCSCTTY, 1));
        CHECK(tcgetsid(0) == getpid() && open("/dev/tty", O_RDWR) >= 0);
        CHECK(write(p[1], "s", 1) == 1);
        while (syscall(10001, getppid()) != 1)
            usleep(1000);
        _exit(0);
    }
    char b;
    CHECK(read(p[0], &b, 1) == 1);
    CHECK(open("/dev/tty", O_RDWR) == -1 && errno == ENXIO);
    struct pollfd fd = {f, POLLIN, 0};
    CHECK(ppoll(&fd, 1, NULL, NULL) == 1 && (fd.revents & POLLHUP));
    CHECK(waitpid(c, &s, 0) == c && !s);
    CHECK(!read(f, &b, 1) && write(f, "x", 1) == -1 && errno == EIO);
    int fresh = open("/dev/console", O_RDWR);
    CHECK(fresh >= 0 && tcgetsid(fresh) == getpid());
    CHECK(write(fresh, "hangup ok\n", 10) == 10);
}
