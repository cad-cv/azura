// Repeated asynchronous timer interrupts during a register-only checksum.
// Handler deliberately destroys live volatile GPR and NEON lanes.
#define _GNU_SOURCE
#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <sys/time.h>
static volatile int ticks;
static void alarm_tick(int n)
{
    assert(n == SIGALRM);
    ticks++;
#ifdef __x86_64__
    asm volatile("xor %%r9d,%%r9d; xor %%r10d,%%r10d; pxor %%xmm0,%%xmm0; pxor %%xmm15,%%xmm15"
        ::: "r9","r10","xmm0","xmm15");
#else
    asm volatile("mov x9,0; mov x10,0; movi v0.16b,0; movi v31.16b,0"
        ::: "x9","x10","v0","v31");
#endif
}

int main(void)
{
    assert(signal(SIGALRM, alarm_tick) == SIG_DFL);
    struct itimerval timer = {{0,10000},{0,10000}}, old;
    assert(!setitimer(ITIMER_REAL,&timer,NULL));
    assert(!getitimer(ITIMER_REAL,&old) && old.it_interval.tv_usec == 10000);
    unsigned long bad;
#ifdef __x86_64__
    static const unsigned char seven[16] __attribute__((aligned(16))) = {7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7},
        eleven[16] __attribute__((aligned(16))) = {11,11,11,11,11,11,11,11,11,11,11,11,11,11,11,11};
    asm volatile(
        "mov $123,%%r9d; mov $321,%%r10d; movdqa %2,%%xmm0; movdqa %3,%%xmm15\n"
        "1: inc %%r9; dec %%r10; lea (%%r9,%%r10),%%r12; cmp $444,%%r12; jne 2f\n"
        "paddb %%xmm15,%%xmm0; psubb %%xmm15,%%xmm0\n"
        "movdqa %%xmm0,%%xmm1; paddb %%xmm15,%%xmm1; pxor %%xmm2,%%xmm2; psadbw %%xmm2,%%xmm1\n"
        "pshufd $0xee,%%xmm1,%%xmm2; paddd %%xmm1,%%xmm2; movd %%xmm2,%%r12d\n"
        "cmp $288,%%r12d; jne 2f; mov (%1),%%r12d; cmp $1001,%%r12d; jb 1b\n"
        "xor %0,%0; jmp 3f; 2: mov $1,%0; 3:"
        : "=&r"(bad) : "r"(&ticks), "m"(seven), "m"(eleven)
        : "r9","r10","r12","xmm0","xmm1","xmm2","xmm15","cc","memory");
#else
    asm volatile(
        "mov x9,123; mov x10,321; movi v0.16b,7; movi v31.16b,11\n"
        "1: add x9,x9,1; sub x10,x10,1; add x12,x9,x10; cmp x12,444; b.ne 2f\n"
        "add v0.16b,v0.16b,v31.16b; sub v0.16b,v0.16b,v31.16b\n"
        "add v1.16b,v0.16b,v31.16b; uaddlv h2,v1.16b; umov w12,v2.h[0]\n"
        "cmp w12,288; b.ne 2f; ldr w12,[%1]; cmp w12,1001; b.lo 1b\n"
        "mov %0,0; b 3f; 2: mov %0,1; 3:"
        : "=r"(bad) : "r"(&ticks) : "x9","x10","x12","v0","v1","v2","v31","cc","memory");
#endif
    assert(!bad && ticks >= 1001);
    assert(!setitimer(ITIMER_REAL,&(struct itimerval){0},NULL));
    puts("sigtime ok");
}
