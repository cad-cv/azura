// What Linux defines differently for each architecture: arm64.
#pragma once
#include <stdint.h>
#define O_DIRECTORY 040000
#define O_NOFOLLOW 0100000
#define O_DIRECT 0200000
#define ELF_MACHINE 183
#define ELF_ENTRY_ALIGN 4
#define AUDIT_ARCH 0xc00000b7U
#define MACHINE_NAME "aarch64"
#define PLATFORM_NAME "virt"
#define CONSOLE_NAME "ttyAMA0"
#define POWER_NAME "PSCI"
#define HWCAP_VALUE 3 // FP and ASIMD
#define BREAK_CODE 1 // siginfo of a breakpoint instruction
#define STACK_ALIGN 16 // of the stack that clone gets, SP faults otherwise
#define MIN_ALTSTACK 5120
#define SIGNAL_FRAME 4704 // checked in sigframe.c
#define EPOLL_EVENT 16
#define EPOLL_FIELDS , pad
#define EPOLL_PACKED
#define SEM_TIMES long operated, changed
struct stat {
    uint64_t dev, ino;
    unsigned mode, links, uid, gid;
    uint64_t rdev, pad;
    long size;
    int blksize, pad2;
    long blocks, times[6], spare;
};
_Static_assert(sizeof(struct stat) == 128, "stat ABI");
