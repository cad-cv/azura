// A throttled disk leaves a read pending across signal delivery.
// Verify both EINTR and SA_RESTART without reusing the DMA buffer.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile sig_atomic_t caught;

static void handler(int sig)
{
    caught = sig;
}

int main(void)
{
    int fd = open("/dev/vda", O_RDONLY);
    char buf[4096];
    assert(fd >= 0 && read(fd, buf, sizeof buf) == sizeof buf);
    for (int retry = 0; retry <= 1; retry++) {
        struct sigaction sa = {.sa_handler = handler, .sa_flags = retry ? SA_RESTART : 0};
        assert(!sigaction(SIGUSR1, &sa, NULL));
        int pid = fork();
        assert(pid >= 0);
        if (!pid) {
            long n = pread(fd, buf, sizeof buf, (1 + retry) * 4096);
            assert(caught == SIGUSR1);
            assert(retry ? n == sizeof buf : n == -1 && errno == EINTR);
            _exit(0);
        }
        for (int i = 0; syscall(10001, pid) != 1; i++) {
            assert(i < 200);
            usleep(1000);
        }
        assert(!kill(pid, SIGUSR1));
        int status;
        assert(waitpid(pid, &status, 0) == pid && !status);
    }
    assert(!close(fd));
    return 0;
}
