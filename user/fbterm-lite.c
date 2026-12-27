// Framebuffer shell. main routes evdev to an interactive PTY, with
// pipes for serial fallback and -c. terminal.h renders output.
#define _GNU_SOURCE
#include "keyboard.h"
#include "fb.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <sys/wait.h>
#include "terminal.h"

static int forward_keys(int keys, int master)
{
    struct input_event events[32];
    int bytes = read(keys, events, sizeof events);
    if (bytes <= 0)
        return -1;
    for (int j = 0; j < bytes / (int)sizeof *events; j++) {
        char seq[4];
        int n = translate(keys, events[j], seq);
        if (events[j].type == 1 && getenv("FBTERM_LOG_KEYS"))
            fprintf(stderr, "key code=%u value=%d bytes=%d\n",
                    events[j].code, events[j].value, n);
        if (n && write(master, seq, n) != n)
            return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    // -l asks for a login like the serial console. It needs a keyboard.
    int login = argc == 2 && !strcmp(argv[1], "-l");
    if (argc != 1 && !login && (argc != 3 || strcmp(argv[1], "-c"))) {
        fputs("usage: fbterm-lite [-l | -c command]\n", stderr);
        return 2;
    }
    fb = screen();
    if (!fb) {
        perror("fb0");
        return 1;
    }
    int keys = argc == 1 || login ? keyboard() : -1;
    while (login && keys < 0) { // not plugged in yet
        sleep(2);
        keys = keyboard();
    }
    int in[2], out[2];
    if (keys >= 0) {
        int master = posix_openpt(O_RDWR | O_NOCTTY);
        char path[32];
        if (master < 0 || grantpt(master) || unlockpt(master) ||
            ptsname_r(master, path, sizeof path))
            return 1;
        int slave = open(path, O_RDWR | O_NOCTTY);
        struct winsize size = {H / 8, W / 8, W, H};
        if (slave < 0 || ioctl(slave, TIOCSWINSZ, &size))
            return 1;
        in[1] = out[0] = master;
        in[0] = out[1] = slave;
    } else if (pipe(in) || pipe(out))
        return 1;
    int child = fork();
    if (child < 0)
        return 1;
    if (!child) {
        if (keys >= 0 && (setsid() < 0 || ioctl(in[0], TIOCSCTTY, 0)))
            _exit(126);
        dup2(in[0], 0);
        dup2(out[1], 1);
        dup2(out[1], 2);
        close(in[0]);
        close(in[1]);
        if (keys >= 0) {
            if (login)
                execl("/sbin/console", "console", NULL);
            else
                execl("/bin/busybox", "ash", "-i", NULL);
            _exit(127);
        }
        close(out[0]);
        close(out[1]);
        if (argc == 3)
            execl("/bin/busybox", "ash", "-c", argv[2], NULL);
        else
            execl("/bin/sh", "sh", NULL);
        _exit(127);
    }
    close(in[0]);
    if (keys < 0)
        close(out[1]);
    struct pollfd f[] = {{out[0], POLLIN, 0}, {keys >= 0 ? keys : 0, POLLIN, 0}};
    if (argc == 3) {
        close(in[1]);
        f[1].fd = -1;
    }
    memset(fb, 0, BYTES);
    glyph(fb, 0);
    while (poll(f, 2, -1) > 0) {
        char buf[512];
        if (f[0].revents) {
            int n = read(out[0], buf, sizeof buf);
            if (n <= 0)
                break;
            render(buf, n);
        }
        if (!f[1].revents)
            continue;
        if (keys >= 0) {
            if (forward_keys(keys, in[1]))
                return 1;
        } else {
            int n = read(0, buf, sizeof buf);
            if (n <= 0) {
                close(in[1]);
                f[1].fd = -1;
                continue;
            }
            if (write(in[1], buf, n) != n)
                return 1;
            render(buf, n);
        }
    }
    munmap(fb, BYTES);
    int status;
    return waitpid(child, &status, 0) != child || status;
}
