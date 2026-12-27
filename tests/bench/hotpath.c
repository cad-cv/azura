// PID 1 of tests/hotorder.py: repeats what programs do all the time, count=
// times. part=0 starts programs, part=1 makes other system calls.
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
static char buf[65536];

static void programs(void)
{
    pid_t pid;
    posix_spawn_file_actions_t a;
    posix_spawn_file_actions_init(&a);
    posix_spawn_file_actions_addopen(&a, 1, "/dev/null", O_WRONLY, 0);
    char *argv[] = {"/bin/busybox", "true", NULL};
    posix_spawn(&pid, argv[0], &a, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&a);
    waitpid(pid, NULL, 0);
    if (!(pid = fork()))
        _exit(0);
    waitpid(pid, NULL, 0);
}

static void *nothing(void *p) { return p; }
static void handler(int sig) { (void)sig; }
static void transfer(int in, int out, size_t n)
{
    if (write(out, buf, n) != (long)n || read(in, buf, n) != (long)n)
        exit(1);
}

static void calls(void)
{
    struct stat st;
    int p[2], s[2], ep = epoll_create1(0), fd = open("/w/file", O_CREAT | O_RDWR, 0644);
    if (fd < 0 || pipe(p) || socketpair(AF_UNIX, SOCK_STREAM, 0, s))
        exit(1);
    transfer(p[0], p[1], 1);
    transfer(s[0], s[1], 1000);
    struct epoll_event e = {.events = EPOLLIN};
    epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &e);
    struct pollfd set = {p[0], POLLIN, 0};
    poll(&set, 1, 0);
    if (write(p[1], buf, 1) == 1)
        epoll_wait(ep, &e, 1, -1);
    if (write(fd, buf, 20000) == 20000 && !lseek(fd, 0, SEEK_SET) && read(fd, buf, 20000) == 20000)
        fstat(fd, &st);
    stat("/bin/busybox", &st);
    access("/bin/missing", R_OK);
    char *m = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (int i = 0; i < 1 << 20; i += 4096)
        m[i] = 1;
    mprotect(m, 4096, PROT_READ);
    munmap(m, 1 << 20);
    pthread_t t;
    pthread_create(&t, NULL, nothing, NULL);
    pthread_join(t, NULL);
    kill(getpid(), SIGUSR1);
    int all[] = {p[0], p[1], s[0], s[1], ep, fd};
    for (int i = 0; i < 6; i++)
        close(all[i]);
    unlink("/w/file");
}

int main(void)
{
    char line[512] = "";
    mount("proc", "/proc", "proc", 0, NULL);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    FILE *f = fopen("/proc/cmdline", "r");
    if (!f || !fgets(line, sizeof line, f))
        return 1;
    fclose(f);
    int count = atoi(strstr(line, "count=") + 6), part = atoi(strstr(line, "part=") + 5);
    signal(SIGUSR1, handler);
    for (int i = 0; i < count; i++)
        part ? calls() : programs();
    printf("HOTPATH DONE\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    for (;;)
        pause();
}
