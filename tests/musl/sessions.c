// Exercise arm64 session IDs, controlling tty acquisition, exec barriers
// and group errors. A pipe keeps each child alive until its checks finish.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <termios.h>
#define CHECK(x) do { if (!(x)) { dprintf(2, "sessions %d errno %d\n", __LINE__, errno); return 1; } } while (0)
#define FAILS(x,e) CHECK((x) == -1 && errno == (e))

int main(int argc, char **argv)
{
    char b;
    if (argc == 3) {
        CHECK(write(atoi(argv[1]), "e", 1) == 1);
        CHECK(read(atoi(argv[2]), &b, 1) == 1);
        return 0;
    }
    int me = getpid(), sid, id = -1, p[2], q[2], status;
    CHECK(getsid(0) == me && getpgid(0) == me && getpgrp() == me);
    CHECK(tcgetsid(0) == me && tcgetpgrp(0) == me);
    CHECK(!ioctl(0, TIOCSCTTY, 0));
    FAILS(setsid(), EPERM);
    FAILS(setpgid(0,0), EPERM);
    FAILS(setpgid(0,-1), EINVAL);
    FAILS(setpgid(999,0), ESRCH);
    FAILS(getpgid(-1), ESRCH);
    FAILS(getsid(999), ESRCH);
    FAILS(ioctl(0, TIOCSPGRP, &id), EINVAL);
    FAILS(tcsetpgrp(0, 999), ESRCH);
    CHECK(!pipe(p) && !pipe(q));
    int c = fork();
    CHECK(c >= 0);
    if (!c) {
        CHECK(read(q[0], &b, 1) == 1 && getpgrp() == getpid());
        FAILS(setsid(), EPERM);
        CHECK(!setpgid(0, me) && getpgrp() == me);
        CHECK(!ioctl(0, TIOCNOTTY));
        FAILS(open("/dev/tty", O_RDWR), ENXIO);
        FAILS(ioctl(0, TIOCSCTTY, 1), EPERM);
        char out[12], in[12];
        snprintf(out, sizeof out, "%d", p[1]);
        snprintf(in, sizeof in, "%d", q[0]);
        execl("/bin/sessions", "sessions", out, in, NULL);
        return 2;
    }
    CHECK(getsid(c) == me && getpgid(c) == me);
    FAILS(setpgid(c,999), EPERM);
    CHECK(!setpgid(c,0) && getpgid(c) == c);
    CHECK(write(q[1], "g", 1) == 1 && read(p[0], &b, 1) == 1 && b == 'e');
    FAILS(setpgid(c,c), EACCES);
    CHECK(write(q[1], "x", 1) == 1 && waitpid(c, &status, 0) == c && !status);
    c = fork();
    CHECK(c >= 0);
    if (!c) {
        CHECK(setsid() == getpid() && getsid(0) == getpid() && getpgrp() == getpid());
        FAILS(open("/dev/tty", O_RDONLY), ENXIO);
        FAILS(tcgetpgrp(0), ENOTTY);
        FAILS(tcsetpgrp(0, getpid()), ENOTTY);
        FAILS(ioctl(0, TIOCGSID, &sid), ENOTTY);
        FAILS(ioctl(0, TIOCSCTTY, 0), EPERM);
        FAILS(setpgid(me,0), ESRCH);
        CHECK(write(p[1], "s", 1) == 1 && read(q[0], &b, 1) == 1);
        return 0;
    }
    CHECK(read(p[0], &b, 1) == 1 && getsid(c) == c);
    FAILS(setpgid(c,me), EPERM);
    FAILS(tcsetpgrp(0,c), EPERM);
    CHECK(write(q[1], "x", 1) == 1 && waitpid(c, &status, 0) == c && !status);
    CHECK(!ioctl(0, TIOCNOTTY));
    FAILS(open("/dev/tty", O_RDONLY), ENXIO);
    CHECK(open("/dev/console", O_RDWR|O_NOCTTY) >= 0);
    FAILS(open("/dev/tty", O_RDONLY), ENXIO);
    CHECK(open("/dev/console", O_RDWR) >= 0);
    CHECK(open("/dev/tty", O_RDWR) >= 0 && tcgetsid(0) == me);
    puts("sessions ok");
}
