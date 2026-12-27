// The page of kernel time that programs read themselves, and the arithmetic
// both sides share, so that a call and the vDSO never disagree. kernel/vdso.c
// fills it, arch/common/vdso/clock.c runs in user space.
#pragma once
#include <stdbool.h>
#include <stdint.h>

// scale and shift never change after boot and wall is a single store, so a
// reader needs no sequence counter.
struct vdso_data {
    uint64_t scale; // nanoseconds = ticks * scale >> shift
    uint64_t wall;  // realtime minus monotonic
    unsigned shift;
    unsigned rdtscp; // x86_64: TSC_AUX holds the CPU number
};

#define VDSO_SIZE 8192     // the ELF image, then struct vdso_data
#define VDSO_SIGRETURN 4080 // offset of the way back from signal handlers, after a nop

static inline uint64_t scale_ticks(const struct vdso_data *d, uint64_t ticks)
{
    return (unsigned __int128)ticks * d->scale >> d->shift;
}

extern union vdso_page { struct vdso_data data; char bytes[4096]; } vdso_page;
void clock_scale(uint64_t frequency);
