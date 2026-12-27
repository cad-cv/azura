// What Linux defines differently for each architecture: x86_64.
#pragma once
#include <stdint.h>
#define O_DIRECTORY 0200000
#define O_NOFOLLOW 0400000
#define O_DIRECT 040000
#define ELF_MACHINE 62
#define ELF_ENTRY_ALIGN 1
#define AUDIT_ARCH 0xc000003eU
#define MACHINE_NAME "x86_64"
#define PLATFORM_NAME "q35"
#define CONSOLE_NAME "ttyS0"
#define POWER_NAME "ACPI"
#define HWCAP_VALUE hwcap_value() // CPUID leaf 1, EDX
unsigned hwcap_value(void);
#define BREAK_CODE 0x80 // siginfo of a breakpoint instruction
#define STACK_ALIGN 1 // of the stack that clone gets
#define MIN_ALTSTACK 2048
#define SIGNAL_FRAME 1280 // checked in sigframe.c
#define EPOLL_EVENT 12
#define EPOLL_FIELDS
#define EPOLL_PACKED __attribute__((packed))
#define SEM_TIMES long operated, hole, changed, hole2
struct stat {
    uint64_t dev, ino, links;
    unsigned mode, uid, gid, pad;
    uint64_t rdev;
    long size, blksize, blocks, times[6], spare[3];
};
_Static_assert(sizeof(struct stat) == 144, "stat ABI");
