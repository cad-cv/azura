// Review: small files of 64 KiB come and go on every CPU, so blocks of the
// volume and slots of the cache change hands all the time.
#include "smp.h"
#include <sys/mount.h>
#include <sys/stat.h>

static void churn(int id)
{
    static char data[65536];
    char path[64];
    memset(data, id + 1, sizeof data);
    sprintf(path, "/mnt/c%d", id);
    assert(!mkdir(path, 0700));
    double end = now() + 6;
    for (unsigned i = 0; now() < end; i++) {
        sprintf(path, "/mnt/c%d/f%u", id, i % 3);
        int f = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
        assert(f >= 0);
        for (int k = 0; k < 4; k++)
            assert(write(f, data, 16384) == 16384);
        assert(!close(f) && !unlink(path));
    }
    sprintf(path, "/mnt/c%d", id);
    assert(!rmdir(path));
    _exit(0);
}

int main(void)
{
    assert(!mkdir("/mnt", 0755) || errno == EEXIST);
    assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    int n = cpus();
    pid_t pid[64];
    for (int i = 0; i < n; i++)
        if (!(pid[i] = fork()))
            churn(i);
    for (int i = 0; i < n; i++) {
        int status;
        assert(waitpid(pid[i], &status, 0) == pid[i] && !status);
    }
    assert(!umount("/mnt") && !rmdir("/mnt"));
    puts("smpchurn ok");
    return 0;
}
