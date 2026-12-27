// close_range: plain, close-on-exec and unshare variants, limits.
// Every expectation also holds on Linux, where this program runs.
#include "unix.h"
#include <sys/syscall.h>
#include <limits.h>

static int range(unsigned first, unsigned last, unsigned flags)
{
    return syscall(436, first, last, flags);
}

int main(void)
{
    alarm(25);
    int base = dup(0);
    for (int i = 1; i < 100; i++)
        assert(dup(0) == base + i);
    FAIL(range(5, 4, 0), EINVAL);
    FAIL(range(base, base, 1), EINVAL);
    FAIL(range(base, base, 8), EINVAL);
    assert(!range(base + 10, base + 19, 0));
    for (int i = 0; i < 100; i++)
        assert((fcntl(base + i, F_GETFD) == 0) == (i < 10 || i > 19));
    assert(!range(base + 15, base + 29, 4) && fcntl(base + 25, F_GETFD) == FD_CLOEXEC);
    assert(fcntl(base + 30, F_GETFD) == 0 && fcntl(base + 15, F_GETFD) == -1);
    pid_t pid = fork();
    if (!pid) {
        assert(!range(base, UINT_MAX, 2 | 4));
        assert(fcntl(base + 99, F_GETFD) == FD_CLOEXEC);
        assert(!range(base, UINT_MAX, 2));
        assert(fcntl(base + 99, F_GETFD) == -1 && dup(0) == base);
        _exit(0);
    }
    reap(pid);
    assert(fcntl(base + 99, F_GETFD) == 0);
    // The last writer of a pipe goes away inside a range.
    int p[2];
    char c;
    assert(!pipe(p) && p[1] == base + 11);
    assert(!range(p[1], base + 50, 0) && !read(p[0], &c, 1));
    assert(!range(base, UINT_MAX, 0) && dup(0) == base);
    puts("closerange ok");
}
