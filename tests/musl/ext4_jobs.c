// Contending appenders on independent descriptions, followed by a
// BusyBox ash pipeline and df on the same writable mount.
#include <assert.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static void reap(int count)
{
    while (count--) {
        int status;
        assert(wait(&status) > 0 && !status);
    }
}

int main(void)
{
    assert(!mkdir("/mnt", 0755) && !mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    for (int i = 0; i < 8; i++) {
        int pid = fork();
        assert(pid >= 0);
        if (!pid) {
            int f = open("/mnt/log", O_CREAT | O_APPEND | O_WRONLY, 0644);
            assert(f >= 0);
            for (int j = 0; j < 500; j++) {
                int data[] = {i, j, ~j};
                assert(write(f, data, sizeof data) == sizeof data);
            }
            _exit(0);
        }
    }
    reap(8);
    int f = open("/mnt/log", O_RDONLY), next[8] = {0}, r[3];
    assert(f >= 0);
    for (int i = 0; i < 4000; i++) {
        assert(read(f, r, sizeof r) == sizeof r);
        assert((unsigned)r[0] < 8 && next[r[0]]++ == r[1] && r[2] == ~r[1]);
    }
    assert(!read(f, r, sizeof r) && !close(f));
    int pid = fork();
    assert(pid >= 0);
    if (!pid) {
        execl("/bin/busybox", "ash", "-ec",
              "cd /mnt; echo hello > x; echo world >> x; "
              "/bin/busybox cat x | /bin/busybox tr a-z A-Z > y; "
              "/bin/busybox mv y result; /bin/busybox rm x; "
              "/bin/busybox df -k /mnt | /bin/busybox grep /mnt",
              (char *)0);
        _exit(127);
    }
    reap(1);
    assert(!umount("/mnt") && !mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    char buf[16];
    f = open("/mnt/result", O_RDONLY);
    assert(f >= 0 && read(f, buf, sizeof buf) == 12 && !memcmp(buf, "HELLO\nWORLD\n", 12));
    assert(!close(f) && !umount("/mnt") && !rmdir("/mnt"));
    return 0;
}
