// Descriptions whose last two owners exit at the same time. Once wait has
// returned for both, they are closed: a pipe hangs up, a watch is gone and a
// write fails with EPIPE.
#include "smp.h"
#include <sys/epoll.h>
#include <sys/eventfd.h>

enum { KIDS = 2, ROUNDS = 3000 };

int main(void)
{
    setbuf(stdout, NULL);
    signal(SIGPIPE, SIG_IGN);
    int n = cpus();
    printf("cpus=%d\n", n);
    long hup = 0, stale = 0, epipe = 0;
    for (int r = 0; r < ROUNDS; r++) {
        int in[2], out[2], ep = epoll_create1(0), ep2 = epoll_create1(0), ev = eventfd(1, EFD_NONBLOCK);
        assert(!pipe2(in, O_NONBLOCK) && !pipe2(out, O_NONBLOCK));
        struct epoll_event e = {.events = EPOLLIN};
        assert(!epoll_ctl(ep, EPOLL_CTL_ADD, in[0], &e));
        assert(!epoll_ctl(ep2, EPOLL_CTL_ADD, ev, &e));
        double at = now() + 300e-6; // shared memory would send the exit the long way
        for (int i = 0; i < KIDS; i++) {
            pid_t pid = fork();
            assert(pid >= 0);
            if (!pid) {
                while (now() < at)
                    if (n <= KIDS)
                        sched_yield();
                _exit(0);
            }
        }
        close(in[1]);
        close(out[0]);
        close(ev);
        for (int i = 0, status; i < KIDS;) {
            pid_t pid = waitpid(-1, &status, r & 1 ? WNOHANG : 0);
            assert(pid >= 0);
            i += pid > 0;
        }
        int first = r % 3; // the first call that takes the kernel lock hides the rest
        for (int i = 0; i < 3; i++)
            switch ((first + i) % 3) {
            case 0: hup += epoll_wait(ep, &e, 1, 0) != 1 || e.events != EPOLLHUP; break;
            case 1: stale += epoll_wait(ep2, &e, 1, 0) != 0; break;
            case 2: epipe += write(out[1], "x", 1) != -1 || errno != EPIPE; break;
            }
        close(in[0]), close(out[1]), close(ep), close(ep2);
    }
    printf("no hangup %ld, event of a closed counter %ld, write without a reader %ld\n", hup, stale, epipe);
    if (hup || stale || epipe)
        return 1;
    puts("smplate ok");
}
