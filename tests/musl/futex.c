// Raw futex ABI, timeout and queue transitions using shared words.
// Test-only syscall 10001 observes enqueue before requeue or wake.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <sched.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include <time.h>
#define F(p,op,n,ts,q,v) syscall(SYS_futex,p,op,n,ts,q,v)
#define FAIL(expr,e) assert((expr) == -1 && errno == (e))

static void handler(int sig) { (void)sig; }
static void reap(pid_t pid)
{
    int st;
    assert(waitpid(pid, &st, 0) == pid && st == 0);
}

int main(void)
{
    int *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(p != MAP_FAILED);
    FAIL(F(p,128,1,0,0,0), EAGAIN);
    FAIL(F((void *)4,0,1,0,0,0), EFAULT);
    FAIL(F(p,9,0,0,0,0), EINVAL);
    struct timespec ts = {0,1000000};
    FAIL(F(p,0,0,&ts,0,0), ETIMEDOUT);
    assert(!clock_gettime(CLOCK_REALTIME, &ts));
    FAIL(F(p,265,0,&ts,0,1), ETIMEDOUT);
    signal(SIGALRM, handler);
    ualarm(20000, 0);
    FAIL(F(p,0,0,0,0,0), EINTR);
    for (int op = 3; op <= 5; op++) {
        pid_t pid = fork();
        assert(pid >= 0);
        if (!pid) {
            assert(!F(p,9,0,0,0,4));
            _exit(0);
        }
        while (!syscall(10001,pid))
            usleep(1000);
        assert(F(p,10,1,0,0,2) == 0);
        if (op == 5) {
            assert(F(p+1,5,0,1,p,0x10001000) == 1 && *p == 1);
            *p = 0;
        } else {
            FAIL(F(p,4,0,1,p+1,1), EAGAIN);
            assert(F(p,op,0,1,p+1,0) == 1);
            assert(!F(p,1,1,0,0,0));
            assert(F(p+1,10,1,0,0,4) == 1);
        }
        reap(pid);
    }
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        long h[] = {(long)(p+2), 8, 0};
        *(long *)(p+2) = (long)h;
        p[4] = getpid();
        assert(!syscall(SYS_set_robust_list,h,24));
        long *ptr, len;
        assert(!syscall(SYS_get_robust_list,0,&ptr,&len) && ptr == h && len == 24);
        _exit(0);
    }
    reap(child);
    assert(p[4] == 0x40000000);
    long cpu = 1;
    assert(!syscall(SYS_sched_setaffinity,0,8,&cpu));
    cpu = 2;
    FAIL(syscall(SYS_sched_setaffinity,0,8,&cpu), EINVAL);
    child = fork();
    assert(child >= 0);
    for (int i = 0; i < 10000; i++) {
        int turn = !child;
        while (__atomic_load_n(p, __ATOMIC_ACQUIRE) != turn) {
            int rc = F(p,0,!turn,0,0,0);
            assert(!rc || errno == EAGAIN);
        }
        __atomic_store_n(p, !turn, __ATOMIC_RELEASE);
        assert(F(p,1,1,0,0,0) >= 0);
        if (!(i % 7))
            assert(!sched_yield());
    }
    if (!child)
        _exit(0);
    int status;
    assert(waitpid(child, &status, __WALL | __WCLONE) == child && !status);
    puts("futex ok");
}
