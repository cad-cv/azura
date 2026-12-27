// Verify errno and TLS across timer rotation. Temporarily use distinct
// thread pointers inside a libc-free loop so equal virtual bases cannot mask bugs.
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
static __thread volatile int value = 42;
int main(void)
{
    int id = getpid();
    if (id <= 0 || value != 42 || write(-1, "", 0) != -1 || errno != EBADF) return 1;
    value = id;
    errno = id+10;
    unsigned long saved, seen, token = id, n = 30000000;
#ifdef __x86_64__
    n = 300000000; // two instructions of a much faster machine
    asm volatile("rdfsbase %0\n wrfsbase %3\n"
                 "1: dec %2\n jne 1b\n"
                 "rdfsbase %1\n wrfsbase %0"
                 : "=&r"(saved), "=&r"(seen), "+r"(n) : "r"(token) : "cc", "memory");
#else
    asm volatile("mrs %0,tpidr_el0\n msr tpidr_el0,%3\n"
                 "1: subs %2,%2,#1\n b.ne 1b\n"
                 "mrs %1,tpidr_el0\n msr tpidr_el0,%0"
                 : "=&r"(saved), "=&r"(seen), "+r"(n) : "r"(token) : "cc", "memory");
#endif
    if (seen != token || value != id || errno != id+10) return 2;
    printf("tls %d ok\n", id);
}
