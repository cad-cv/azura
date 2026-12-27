// Race two processes in one directory. Force interleaving with live fds,
// rename over a victim, and verify inode and block recovery after remount.
#include <assert.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/wait.h>
#include <unistd.h>

static void churn(int id)
{
    char src[32], dst[32];
    snprintf(src, sizeof src, "/mnt/src%d", id);
    snprintf(dst, sizeof dst, "/mnt/dst%d", id);
    for (int i = 0; i < 400; i++) {
        int f = open(src, O_CREAT | O_EXCL | O_RDWR, 0644);
        int g = open(dst, O_CREAT | O_EXCL | O_RDWR, 0600);
        int value = 2 * i + id, got;
        assert(f >= 0 && g >= 0 && write(f, &value, sizeof value) == sizeof value);
        sched_yield();
        assert(!rename(src, dst) && !close(f));
        f = open(dst, O_RDONLY);
        assert(f >= 0 && !unlink(dst) && !close(g));
        assert(read(f, &got, sizeof got) == sizeof got && got == value);
        assert(!close(f));
    }
}

int main(void)
{
    assert(!mkdir("/mnt", 0755));
    assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    struct statfs before, after;
    assert(!statfs("/mnt", &before));
    int pid = fork();
    assert(pid >= 0);
    if (!pid) {
        churn(1);
        _exit(0);
    }
    churn(0);
    int status;
    assert(waitpid(pid, &status, 0) == pid && !status);
    assert(!umount("/mnt"));
    assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    assert(!statfs("/mnt", &after));
    assert(before.f_bfree == after.f_bfree && before.f_ffree == after.f_ffree);
    assert(!umount("/mnt") && !rmdir("/mnt"));
    return 0;
}
