// Install the interpreter and dependency set on a fresh ext4 mount.
// Execute the dynamic app after remounting read-only to force disk reads.
#include <assert.h>
#include <fcntl.h>
#include <sys/mount.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __x86_64__
#define LOADER "/lib/ld-musl-x86_64.so.1"
#else
#define LOADER "/lib/ld-musl-aarch64.so.1"
#endif
int main(void)
{
    const char *names[] = {LOADER, "/lib/libdep.so", "/lib/plugin.so"};
    int src[3];
    for (int i = 0; i < 3; i++) {
        src[i] = open(names[i], O_RDONLY);
        assert(src[i] >= 0);
    }
    assert(!mount("/dev/vda", "/lib", "ext4", 0, NULL));
    for (int i = 0; i < 3; i++) {
        int fd = open(names[i], O_WRONLY | O_CREAT, 0755);
        assert(fd >= 0);
        char buf[4096];
        ssize_t n;
        while ((n = read(src[i], buf, sizeof buf)) > 0)
            assert(write(fd, buf, n) == n);
        assert(!n && !close(src[i]) && !close(fd));
    }
    assert(!umount("/lib") && !mount("/dev/vda", "/lib", "ext4", MS_RDONLY, NULL));
    pid_t pid = fork();
    if (!pid) {
        execl("/bin/dynapp", "dynapp", NULL);
        _exit(1);
    }
    int status;
    assert(pid > 0 && waitpid(pid, &status, 0) == pid && !status);
    assert(!umount("/lib"));
    return 0;
}
