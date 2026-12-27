// Start the actual framebuffer terminal, wait for its cursor and let
// QMP type commands. Require a successful exit and verified screendump.
#include "../../user/keyboard.h"
#include <assert.h>
#include <string.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static void press(int fd, int code, int value, const char *expected)
{
    char seq[4];
    int n = translate(fd, (struct input_event){0, 0, 1, code, value}, seq);
    assert(n == (int)strlen(expected) && !memcmp(seq, expected, n));
}

static void layout(void)
{
    int fd = keyboard();
    assert(fd >= 3);
    press(fd, 58, 1, "");
    press(fd, 58, 0, "");
    press(fd, 30, 1, "A");
    press(fd, 42, 1, "");
    press(fd, 30, 2, "a");
    press(fd, 2, 1, "!");
    press(fd, 42, 0, "");
    press(fd, 97, 1, "");
    press(fd, 46, 1, "\003");
    press(fd, 97, 0, "");
    press(fd, 56, 1, "");
    press(fd, 30, 1, "\033A");
    press(fd, 56, 0, "");
    press(fd, 103, 1, "\033[A");
    press(fd, 108, 1, "\033[B");
    press(fd, 106, 1, "\033[C");
    press(fd, 105, 1, "\033[D");
    press(fd, 14, 1, "\177");
    press(fd, 28, 1, "\r");
    press(fd, 15, 1, "\t");
    press(fd, 1, 1, "\033");
    assert(!close(fd));
}

int main(void)
{
    layout();
    int fd = open("/dev/fb0", O_RDWR);
    volatile unsigned *fb = mmap(NULL, 3145728, 3, MAP_SHARED, fd, 0);
    assert(fb != MAP_FAILED && !close(fd));
    int child = fork(), status;
    assert(child >= 0);
    if (!child) {
        execl("/bin/fbterm-lite", "fbterm-lite", NULL);
        _exit(127);
    }
    for (;;) {
        int ready = 0;
        for (int i = 0; i < 1024 * 128; i += 8)
            if (fb[i] == 0xffffff && fb[i + 7] == 0xffffff)
                ready = 1;
        if (ready)
            break;
        sched_yield();
    }
    puts("keyboard ready");
    fflush(stdout);
    assert(waitpid(child, &status, 0) == child && !status);
    puts("shell done");
    fflush(stdout);
    char c;
    assert(read(0, &c, 1) == 1 && c == '\n');
    puts("fbkeys ok");
}
