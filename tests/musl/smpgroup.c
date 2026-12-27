// rev-task: execve on all cores inside a cgroup with a memory limit. Every
// page is charged to the group, which measures the spaces of all its members.
#include "smp.h"
#include <sys/mount.h>
#include <sys/stat.h>
#define G "/tmp/cg/lim"
static void put(const char *file, const char *text)
{
    int fd = open(file, O_WRONLY);
    if (fd < 0 || write(fd, text, strlen(text)) < 0)
        printf("%s: errno %d\n", file, errno), fflush(stdout), abort();
    close(fd);
}
int main(int argc, char **argv)
{
    if (argc == 1 && !strcmp(argv[0], "child"))
        _exit(7);
    printf("cpus=%d\n", cpus());
    fflush(stdout);
    mkdir("/tmp", 0755);
    assert(!mkdir("/tmp/cg", 0755) && !mount("cg", "/tmp/cg", "cgroup2", 0, NULL));
    put("/tmp/cg/cgroup.subtree_control", "+memory");
    assert(!mkdir(G, 0755));
    put(G "/memory.max", "2M");
    pid_t pid[12];
    for (int i = 0; i < 12; i++)
        if (!(pid[i] = fork())) {
            char me[16];
            snprintf(me, sizeof me, "%d", getpid());
            put(G "/cgroup.procs", me);
            for (int n = 0; n < 1500; n++) {
                int status = 0;
                pid_t c = fork();
                if (!c) {
                    execl("/bin/smpgroup", "child", (char *)0);
                    _exit(98);
                }
                assert(c > 0 && waitpid(c, &status, 0) == c);
                if (!WIFEXITED(status) || WEXITSTATUS(status) != 7)
                    printf("child: %x\n", status), fflush(stdout), _exit(1);
            }
            _exit(0);
        }
    usleep(300000);
    char used[32] = {0};
    int fd = open(G "/memory.current", O_RDONLY);
    read(fd, used, 31);
    close(fd);
    printf("in use %s", used);
    fflush(stdout);
    int bad = 0;
    for (int i = 0; i < 12; i++) {
        int status;
        assert(waitpid(pid[i], &status, 0) == pid[i]);
        bad += status != 0;
    }
    assert(!rmdir(G));
    put("/tmp/cg/cgroup.subtree_control", "-memory");
    assert(!umount("/tmp/cg") && !rmdir("/tmp/cg"));
    if (!bad)
        puts("smpgroup ok");
    return bad;
}
