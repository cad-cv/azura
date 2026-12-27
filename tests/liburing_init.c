// PID 1 of the liburing guest: runs the programs named in /list one by one,
// starting at from= on the command line, and reports to tests/liburing.py.
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>

static int run(const char *name)
{
    int status = -1;
    pid_t pid = fork();
    if (!pid) {
        char path[300];
        setsid();
        dup2(open("/dev/null", O_RDWR), 0);
        snprintf(path, sizeof path, "./%s", name);
        execl(path, path, NULL);
        _exit(127);
    }
    int left = LIMIT * 100;
    while (pid > 0 && !waitpid(pid, &status, WNOHANG) && --left)
        usleep(10000);
    kill(-1, SIGKILL); // and whatever it left behind
    if (!left)
        waitpid(pid, &status, 0);
    while (waitpid(-1, NULL, 0) > 0)
        ;
    return !left ? 137 : WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

int main(void)
{
    char name[256], line[2048] = "", *from;
    mount("proc", "/proc", "proc", 0, NULL);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    umount("/tmp"); // the tmpfs is too small for sparse files of 4 GiB
    FILE *f = fopen("/proc/cmdline", "r");
    if (f && fgets(line, sizeof line, f))
        line[strcspn(line, "\n")] = 0;
    from = strstr(line, "from=");
    from = from ? strtok(from + 5, " ") : NULL;
    FILE *list = fopen("/list", "re");
    if (chdir("/t") || !list)
        return 1;
    while (fscanf(list, "%255s", name) == 1) {
        if (from && strcmp(from, name))
            continue;
        from = NULL;
        printf("\n@@ start %s\n", name);
        fflush(stdout);
        int code = run(name);
        printf("\n@@ end %s %d\n", name, code);
        fflush(stdout);
    }
    sync();
    printf("@@ done\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 0;
}
