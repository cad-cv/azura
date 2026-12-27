// Probe process, time, resource and random APIs through musl.
// Accumulate failures so every independent call appears in discovery logs.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/utsname.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <time.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
int main(void)
{
    struct winsize w;
    int bad = ioctl(1,TIOCGWINSZ,&w) || !w.ws_col || !w.ws_row;
    bad |= getpid() != 1;
    bad |= syscall(SYS_gettid) != 1;
    bad |= getuid() | geteuid() | getgid() | getegid();
    gid_t group = 123;
    bad |= getgroups(0, NULL) || getgroups(1, &group) || group != 123;
    bad |= syscall(SYS_getgroups, -1, NULL) != -1 || errno != EINVAL;
    sigset_t set, old;
    sigemptyset(&set);
    sigaddset(&set,SIGUSR1);
    bad |= sigprocmask(SIG_BLOCK,&set,NULL);
    bad |= sigprocmask(SIG_UNBLOCK,&set,&old) || !sigismember(&old,SIGUSR1);
    struct sigaction act = {.sa_handler=SIG_IGN};
    bad |= sigaction(SIGUSR1,&act,NULL);
    struct timespec start = {0}, end = {0}, delay = {0,2000000};
    bad |= clock_gettime(CLOCK_MONOTONIC,&start);
    bad |= syscall(SYS_nanosleep,&delay,NULL);
    bad |= clock_nanosleep(CLOCK_MONOTONIC,0,&delay,NULL);
    bad |= clock_gettime(CLOCK_MONOTONIC,&end);
    bad |= (end.tv_sec-start.tv_sec)*1000000000L+end.tv_nsec-start.tv_nsec < 4000000;
    struct utsname u;
#ifdef __x86_64__
    bad |= uname(&u) || strcmp(u.machine,"x86_64");
#else
    bad |= uname(&u) || strcmp(u.machine,"aarch64");
#endif
    unsigned char a[32], b[32];
    bad |= getrandom(a,32,0) != 32 || getrandom(b,32,0) != 32 || !memcmp(a,b,32);
    // Long requests come back whole, up to a bad part of the buffer.
    size_t much = 1 << 20;
    unsigned char *r = mmap(NULL,much,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    int fd = open("/dev/urandom",O_RDONLY);
    bad |= r == MAP_FAILED || fd < 0 || getrandom(r,much,0) != (ssize_t)much || !memcmp(r+much-64,r+much-32,32);
    bad |= read(fd,r,much) != (ssize_t)much || close(fd);
    bad |= munmap(r+4096,much-4096) || getrandom(r,8192,0) != 4096 || munmap(r,4096);
    bad |= syscall(SYS_madvise,0,0,0);
    struct timespec resolution;
    bad |= syscall(113,6,&resolution) || resolution.tv_nsec >= 1000000000;
    bad |= syscall(114,1,&resolution) || resolution.tv_sec || resolution.tv_nsec <= 0;
    bad |= syscall(114,0,NULL) || syscall(114,999,NULL) != -1 || errno != EINVAL;
    unsigned h[2] = {0}, caps[6];
    bad |= syscall(90,h,NULL) || h[0] != 0x20080522 || syscall(90,h,caps);
    bad |= caps[0] != caps[1] || caps[2] || caps[3] != 0x1ff || caps[4] != 0x1ff || caps[5];
    h[1] = -1;
    bad |= syscall(90,h,caps) != -1 || errno != EINVAL;
    bad |= prctl(35,8,0,0,0) != -1 || errno != EINVAL;
    bad |= syscall(425,1,NULL) != -1 || errno != EFAULT;
    char path[64];
    FILE *cg = fopen("/proc/self/cgroup","r");
    bad |= !cg || !fgets(path,sizeof path,cg) || strcmp(path,"0::/\n") || fclose(cg);
    FILE *sig = fopen("/proc/version_signature","r");
    bad |= !sig || !fgets(path,sizeof path,sig) || !strstr(path,"0.1") || fclose(sig);
    struct rlimit lim;
    bad |= prlimit(0,RLIMIT_STACK,NULL,&lim) || lim.rlim_cur != 65536;
    bad |= prlimit(0,RLIMIT_NOFILE,NULL,&lim) || lim.rlim_cur != 1024 || lim.rlim_max != 1024;
    char name[16] = {0};
    bad |= prctl(PR_GET_NAME, name) || strcmp(name, "services");
    bad |= prctl(PR_GET_DUMPABLE) != 1;
    bad |= prctl(PR_SET_NAME, "0123456789abcdef");
    bad |= prctl(PR_GET_NAME, name) || strcmp(name, "0123456789abcde");
    if (bad) return 1;
    puts("services ok");
}
