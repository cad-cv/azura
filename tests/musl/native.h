// Included in front of every test for x86_64. Numbers written out in a
// syscall() are those of arm64, names already have the value of this machine.
#pragma once
#define _GNU_SOURCE
#include <unistd.h>

__attribute__((always_inline)) static inline long native_number(const char *text, long nr)
{
    if (*text > '9' || *text < '0' || nr >= 424)
        return nr;
    switch (nr) {
    case 52: return 91;   // fchmod
    case 53: return 268;  // fchmodat
    case 71: return 40;   // sendfile
    case 90: return 125;  // capget
    case 91: return 126;  // capset
    case 113: return 228; // clock_gettime
    case 114: return 229; // clock_getres
    case 163: return 97;  // getrlimit
    case 164: return 160; // setrlimit
    case 223: return 221; // fadvise64
    case 282: return 323; // userfaultfd
    }
    __builtin_trap(); // add it here
}
#define syscall(nr, ...) syscall(native_number(#nr, nr) __VA_OPT__(,) __VA_ARGS__)
