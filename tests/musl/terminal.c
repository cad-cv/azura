// Scripted libc tty integration. Checks editing, exact output,
// ioctl ABI, poll boundaries and the four noncanonical read modes.
#define _GNU_SOURCE
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#define CHECK(x) do { if (!(x)) { dprintf(2, "failed %d\n", __LINE__); return 1; } } while (0)
#define SAY(s) CHECK(write(1, s, sizeof(s)-1) == sizeof(s)-1)

static long ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int main(void)
{
    struct termios a = {0}, b = {0};
    struct winsize w;
    char buf[128];
    int p[2], n;
    CHECK(isatty(0) && isatty(1) && !pipe(p) && !isatty(p[0]));
    CHECK(!isatty(open("/bin/terminal", O_RDONLY)));
    CHECK(!ttyname_r(0, buf, sizeof buf) && !strcmp(buf, "/dev/console"));
    CHECK(!strcmp(ttyname(1), buf));
    CHECK(!ioctl(0, TIOCGWINSZ, &w) && w.ws_col == 80 && w.ws_row == 24);
    w.ws_col++;
    CHECK(!ioctl(0, TIOCSWINSZ, &w));
    w.ws_col = 0;
    CHECK(!ioctl(1, TIOCGWINSZ, &w) && w.ws_col == 81);
    CHECK(!tcgetattr(0, &a));
    CHECK((a.c_lflag & (ECHO|ICANON|ISIG)) == (ECHO|ICANON|ISIG));
    struct pollfd fd = {0, POLLIN, 0};
    SAY("edit\n");
    CHECK(ppoll(&fd, 1, &(struct timespec){0,80000000}, NULL) == 0);
    CHECK(!ioctl(0, FIONREAD, &n) && n == 0);
    CHECK(ppoll(&fd, 1, NULL, NULL) == 1 && fd.revents == POLLIN);
    CHECK(!ioctl(0, FIONREAD, &n) && n == 4);
    CHECK(read(0, buf, sizeof buf) == 4 && !memcmp(buf, "abd\n", 4));
    a.c_lflag &= ~ECHO;
    CHECK(!tcsetattr(0, TCSADRAIN, &a));
    SAY("silent\n");
    CHECK(read(0, buf, sizeof buf) == 5 && !memcmp(buf, "hi \003\n", 5));
    CHECK(!read(0, buf, sizeof buf));
    CHECK(read(0, buf, sizeof buf) == 3 && !memcmp(buf, "end", 3));
    SAY("raw\n");
    cfmakeraw(&a);
    CHECK(!(a.c_lflag & (ECHO|ICANON|ISIG)) && !(a.c_oflag & OPOST));
    a.c_cc[VMIN] = 1;
    a.c_cc[VTIME] = 0;
    CHECK(!tcsetattr(0, TCSANOW, &a) && !tcgetattr(0, &b));
    CHECK(!memcmp(&a, &b, 36));
    SAY("byte\n");
    CHECK(ppoll(&fd, 1, NULL, NULL) == 1 && fd.revents == POLLIN);
    CHECK(read(0, buf, 1) == 1 && *buf == 3);
    a.c_cc[VMIN] = 0;
    a.c_cc[VTIME] = 5;
    CHECK(!tcsetattr(0, TCSAFLUSH, &a));
    long start = ms();
    CHECK(!read(0, buf, 10) && ms()-start >= 490 && ms()-start < 1500);
    a.c_cc[VTIME] = 0;
    CHECK(!tcsetattr(0, TCSANOW, &a) && !read(0, buf, 10));
    a.c_cc[VMIN] = 4;
    CHECK(!tcsetattr(0, TCSANOW, &a));
    SAY("four\n");
    CHECK(read(0, buf, 4) == 4 && !memcmp(buf, "1234", 4));
    a.c_cc[VTIME] = 2;
    CHECK(!tcsetattr(0, TCSADRAIN, &a));
    SAY("inter\n");
    start = ms();
    CHECK(read(0, buf, 8) == 2 && !memcmp(buf, "xy", 2) && ms()-start >= 290);
    SAY("discard\n");
    CHECK(ppoll(&fd, 1, NULL, NULL) == 1);
    CHECK(!ioctl(0, FIONREAD, &n) && n > 0);
    CHECK(!tcsetattr(0, TCSAFLUSH, &a));
    CHECK(!ioctl(0, FIONREAD, &n) && !n);
    CHECK(!tcflush(0, TCIOFLUSH) && !tcdrain(1));
    CHECK(!ioctl(0, TIOCOUTQ, &n) && !n);
    puts("terminal ok");
}
