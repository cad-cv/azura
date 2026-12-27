// Check the arm64 syscall assignments, copy fault rollback and name
// limits.
#include "unix.h"
#include <sys/syscall.h>

#ifdef __x86_64__
_Static_assert(SYS_socket == 41 && SYS_socketpair == 53 && SYS_bind == 49 && SYS_listen == 50 &&
                   SYS_accept == 43 && SYS_connect == 42 && SYS_getsockname == 51 &&
                   SYS_getpeername == 52 && SYS_sendto == 44 && SYS_recvfrom == 45 &&
                   SYS_setsockopt == 54 && SYS_getsockopt == 55 && SYS_shutdown == 48 &&
                   SYS_sendmsg == 46 && SYS_recvmsg == 47 && SYS_accept4 == 288,
               "x86_64 socket ABI");
#else
_Static_assert(SYS_socket == 198 && SYS_socketpair == 199 && SYS_bind == 200 && SYS_listen == 201 &&
                   SYS_accept == 202 && SYS_connect == 203 && SYS_getsockname == 204 &&
                   SYS_getpeername == 205 && SYS_sendto == 206 && SYS_recvfrom == 207 &&
                   SYS_setsockopt == 208 && SYS_getsockopt == 209 && SYS_shutdown == 210 &&
                   SYS_sendmsg == 211 && SYS_recvmsg == 212 && SYS_accept4 == 242,
               "arm64 socket ABI");
#endif

int main(void)
{
    FAIL(syscall(SYS_recvmmsg, -1, 0, 0, 0, 0), EBADF);
    FAIL(syscall(SYS_sendmmsg, -1, 0, 0, 0), EBADF);
    FAIL(syscall(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, 1), EFAULT);
    int s = endpoint(SOCK_STREAM);
    assert(s == 3);
    FAIL(syscall(SYS_bind, s, 1, 6), EFAULT);
    struct sockaddr_un path = PATH_ADDR;
    memset(path.sun_path + 5, 'x', sizeof path.sun_path - 5);
    assert(!bind(s, SA(path), sizeof path));
    char name[sizeof path + 1];
    socklen_t len = sizeof name;
    assert(!getsockname(s, (void *)name, &len) && len == sizeof name);
    assert(!memcmp(name, &path, sizeof path) && name[sizeof path] == 0);
    assert(!unlink(name + 2));
    close(s);

    int sv[2];
    pair(SOCK_DGRAM, sv);
    FAIL(syscall(SYS_sendto, sv[0], 1, 1, 0, 0, 0), EFAULT);
    char b;
    FAIL(recv(sv[1], &b, 1, MSG_DONTWAIT), EAGAIN);
    assert(write(sv[0], "x", 1) == 1);
    FAIL(syscall(SYS_recvfrom, sv[1], 1, 1, 0, 0, 0), EFAULT);
    assert(recv(sv[1], &b, 1, 0) == 1 && b == 'x');
    close(sv[0]);
    close(sv[1]);
    puts("sockabi ok");
}
