// Test Linux raw brk, fixed replacement and partial mapping changes.
// Also checks PROT_NONE and holes through checked kernel copies.
#define _GNU_SOURCE
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
#ifdef __x86_64__
#define CODE0 0x00002ab8 // mov $42, %eax
#define CODE1 0x0000c300 // ret
#else
#define CODE0 0x52800540 // mov w0, #42
#define CODE1 0xd65f03c0 // ret
#endif
#define FLAGS (MAP_PRIVATE|MAP_ANONYMOUS)
int main(void)
{
    long b = syscall(SYS_brk, 0);
    if (b <= 0 || syscall(SYS_brk,b+1) != b+1) return 1;
    *(volatile char *)b = 7;
    char *p = (char *)(b+4096);
    if (mmap(p,12288,3,FLAGS|MAP_FIXED,-1,0) != p ||
        syscall(SYS_brk,b+8192) != b+1) return 2;
    p[0] = p[4096] = p[8192] = 42;
    if (mprotect(p+4096,4096,PROT_NONE) || write(1,p+4096,1) != -1 ||
        errno != EFAULT || mprotect(p+4096,4096,3) || p[4096] != 42) return 3;
    if (mmap(p+4096,4096,3,FLAGS|MAP_FIXED,-1,0) != p+4096 || p[4096]) return 4;
    if (munmap(p+4096,1) || write(1,p+4096,1) != -1 || errno != EFAULT ||
        !mprotect(p,12288,1) || errno != ENOMEM) return 5;
    p[0]++;
    if (p[0] != 43 || p[8192] != 42 || munmap(p,12288) ||
        syscall(SYS_brk,b) != b) return 6;
    unsigned *code = mmap(NULL,4096,3,FLAGS,-1,0);
    if (code == MAP_FAILED) return 7;
    code[0] = CODE0;
    code[1] = CODE1;
    if (mprotect(code,4096,PROT_READ|PROT_EXEC) || ((int (*)(void))code)() != 42 ||
        munmap(code,4096)) return 8;
    size_t span = 2UL << 30;
    p = mmap(NULL, span, PROT_NONE, FLAGS|MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED || ((unsigned long)p & 4095)) return 9;
    code = (unsigned *)(p + span - 4096);
    if (mmap(code,4096,3,FLAGS|0x100000,-1,0) != MAP_FAILED || errno != EEXIST ||
        !syscall(SYS_mprotect,(char *)code+1,1,7) || errno != EINVAL || mprotect(code,1,7)) return 10;
    code[0] = CODE0;
    code[1] = CODE1;
    __builtin___clear_cache((char *)code, (char *)(code + 2));
    if (((int (*)(void))code)() != 42 || mprotect(code,4096,0) ||
        mprotect(code,4096,3) || !code[0]) return 11;
    if (madvise(code,1,MADV_DONTNEED) || code[0] ||
        !madvise(code,1,999) || errno != EINVAL || munmap(p,span) ||
        !madvise(code,1,MADV_NORMAL) || errno != ENOMEM) return 12;
    puts("vm ok");
}
