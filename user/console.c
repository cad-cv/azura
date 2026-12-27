// Terminal launcher run by sysvinit on each respawn. main takes the terminal
// and execs a root shell, or /bin/login if the image asks for one. "console
// screen" does the same on the framebuffer through fbterm-lite.
#include <errno.h>
#include <fcntl.h>
#include <shadow.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

// make mkimg creates this file, no package owns it and older disks lack it.
#define MARKER "/etc/console-login"

// "autologin" on the kernel command line opens the shell anyway, for a lost
// password and for scripts. Who sets the command line owns the machine.
static bool ask(void)
{
    char line[1100] = "";
    if (access(MARKER, F_OK) && errno == ENOENT)
        return false;
    FILE *f = fopen("/proc/cmdline", "r");
    if (f && !fgets(line, sizeof line, f))
        *line = 0;
    if (f)
        fclose(f);
    for (char *word = strtok(line, " \n"); word; word = strtok(NULL, " \n"))
        if (!strcmp(word, "autologin"))
            return false;
    return true;
}

static bool unset(void)
{
    struct spwd *root = getspnam("root");
    return root && !strcmp(root->sp_pwdp, "*");
}

// A fresh image has no root password. Whoever sits here first chooses it,
// on one terminal at a time.
static void first_password(void)
{
    if (!unset())
        return;
    int lock = open("/run/console.lock", O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lock >= 0 && flock(lock, LOCK_EX | LOCK_NB)) {
        puts("Another terminal asks for the first root password.");
        flock(lock, LOCK_EX);
    }
    if (unset()) {
        puts("\nThis system has no root password yet. Choose one.");
        pid_t pid = fork();
        if (!pid) {
            execl("/usr/bin/passwd", "passwd", "root", (char *)NULL);
            perror("/usr/bin/passwd");
            _exit(127);
        }
        waitpid(pid, NULL, 0);
    }
    if (lock >= 0)
        close(lock);
    if (unset()) {
        puts("Still no password. To get a shell without one, boot with \"autologin\".");
        sleep(2);
        exit(1); // and init starts over
    }
}

// The last program may have left the terminal raw or without echo.
static void sane(void)
{
    struct termios t;
    if (tcgetattr(0, &t))
        return;
    t.c_iflag = (t.c_iflag & ~(IGNCR | INLCR | IXOFF)) | ICRNL | IXON;
    t.c_oflag |= OPOST | ONLCR;
    t.c_lflag = (t.c_lflag & ~NOFLSH) | ISIG | ICANON | ECHO | ECHOE | ECHOK | IEXTEN;
    tcsetattr(0, TCSANOW, &t);
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "screen")) {
        int fb = ask() ? open("/dev/fb0", O_RDWR) : -1;
        while (fb < 0) // nothing to do, and an exit would start us again
            pause();
        close(fb);
        execl("/bin/fbterm-lite", "fbterm-lite", "-l", (char *)NULL);
        perror("/bin/fbterm-lite");
        sleep(5);
        return 127;
    }
    // sysvinit already made us a session leader; steal the boot console.
    if (ioctl(0, TIOCSCTTY, 1) < 0)
        perror("TIOCSCTTY");
    // A login on the console gave it to that user.
    if (fchown(0, 0, 5) || fchmod(0, 0600))
        perror("console owner");
    if (ask()) {
        sane();
        first_password();
        setenv("TERM", "vt100", 1);
        execl("/bin/login", "login", (char *)NULL);
        perror("/bin/login"); // and no shell instead
        sleep(5);
        return 127;
    }
    setenv("HOME", "/root", 1);
    const char *shell = getenv("BOOT_SHELL");
    if (!shell || strcmp(shell, "ash"))
        execl("/bin/bash", "-bash", (char *)NULL);
    execl("/bin/sh", "-sh", "-i", (char *)NULL); // also without a usable Bash
    perror("exec");
    return 127;
}
