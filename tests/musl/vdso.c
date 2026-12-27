// The vDSO: found through the auxiliary vector and complete, in step with the
// system calls on every CPU, follows clock_settime, survives fork and exec,
// cannot be written, and brings signal handlers back that name no restorer.
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("vdso line %d errno %d\n", __LINE__, errno); fflush(stdout); return 1; } } while (0)
#define SECOND 1000000000L
#ifdef __x86_64__
#define NAME(n) "__vdso_" n
#define VERSION "LINUX_2.6"
#else
#define NAME(n) "__kernel_" n
#define VERSION "LINUX_2.6.39"
#endif

static int (*gettime)(clockid_t, struct timespec *);
static int (*timeofday)(struct timeval *, int *);

static void *symbol(const char *name)
{
    char *base = (char *)getauxval(AT_SYSINFO_EHDR);
    Elf64_Ehdr *h = (void *)base;
    Elf64_Phdr *p = (void *)(base + h->e_phoff);
    Elf64_Sym *syms = NULL;
    Elf64_Verdef *def = NULL;
    Elf64_Half *versions = NULL;
    Elf32_Word *hash = NULL;
    char *strings = NULL;
    for (int i = 0; i < h->e_phnum; i++)
        if (p[i].p_type == PT_DYNAMIC)
            for (Elf64_Dyn *d = (void *)(base + p[i].p_offset); d->d_tag; d++) {
                void *at = base + d->d_un.d_ptr;
                switch (d->d_tag) {
                case DT_SYMTAB: syms = at; break;
                case DT_STRTAB: strings = at; break;
                case DT_HASH: hash = at; break;
                case DT_VERSYM: versions = at; break;
                case DT_VERDEF: def = at; break;
                }
            }
    if (!syms || !strings || !hash || !versions || !def)
        return NULL;
    for (unsigned i = 1; i < hash[1]; i++) {
        if (strcmp(strings + syms[i].st_name, name) || !syms[i].st_shndx)
            continue;
        for (Elf64_Verdef *v = def;; v = (void *)((char *)v + v->vd_next)) {
            if (v->vd_ndx == (versions[i] & 0x7fff))
                return strcmp(strings + ((Elf64_Verdaux *)((char *)v + v->vd_aux))->vda_name, VERSION)
                           ? NULL : base + syms[i].st_value;
            if (!v->vd_next)
                return NULL;
        }
    }
    return NULL;
}

static long fast(clockid_t c)
{
    struct timespec ts;
    return gettime(c, &ts) || (unsigned long)ts.tv_nsec >= SECOND ? -1 : ts.tv_sec * SECOND + ts.tv_nsec;
}
static long slow(clockid_t c)
{
    struct timespec ts;
    return syscall(SYS_clock_gettime, c, &ts) ? -1 : ts.tv_sec * SECOND + ts.tv_nsec;
}

// Whatever order they are asked in, time never runs backwards.
static void *order(void *result)
{
    static const clockid_t clocks[] = {CLOCK_MONOTONIC, CLOCK_REALTIME, CLOCK_BOOTTIME, CLOCK_MONOTONIC_RAW, CLOCK_TAI};
    long last[5] = {0};
    for (int i = 0; i < 40000; i++) {
        int k = i % 5;
        long now = i / 5 % 2 ? fast(clocks[k]) : slow(clocks[k]);
        if (now < last[k])
            *(int *)result = 1;
        last[k] = now;
        if (i % 1000 == 0)
            sched_yield();
    }
    return NULL;
}

static int ordered(void)
{
    pthread_t t[6];
    int bad[6] = {0};
    for (int i = 0; i < 6; i++)
        CHECK(!pthread_create(&t[i], NULL, order, &bad[i]));
    for (int i = 0; i < 6; i++)
        CHECK(!pthread_join(t[i], NULL) && !bad[i]);
    return 0;
}

static int values(void)
{
    struct timespec ts;
    struct timeval tv;
    int zone[2] = {7, 7};
    CHECK(gettime(999, &ts) == -EINVAL && gettime(-1, &ts) != 0);
    CHECK(!gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) && !gettime(CLOCK_THREAD_CPUTIME_ID, &ts));
    long before = slow(CLOCK_REALTIME);
    CHECK(!timeofday(&tv, zone) && !zone[0] && !zone[1]);
    long now = tv.tv_sec * SECOND + tv.tv_usec * 1000;
    CHECK(now >= before / 1000 * 1000 && now <= slow(CLOCK_REALTIME) && !timeofday(NULL, NULL));
    // The wall clock moves for both at once.
    ts = (struct timespec){before / SECOND + 5000, 0};
    CHECK(!clock_settime(CLOCK_REALTIME, &ts));
    long later = fast(CLOCK_REALTIME);
    CHECK(later >= ts.tv_sec * SECOND && later < (ts.tv_sec + 100) * SECOND && time(NULL) >= ts.tv_sec);
    ts.tv_sec -= 5000;
    CHECK(!clock_settime(CLOCK_REALTIME, &ts));
    CHECK(fast(CLOCK_REALTIME) < later);
    return 0;
}

#ifdef __x86_64__
static int cpus(void)
{
    int (*getcpu)(unsigned *, unsigned *, void *) = symbol(NAME("getcpu"));
    long (*seconds)(long *) = symbol(NAME("time"));
    long out;
    CHECK(getcpu && seconds && seconds(&out) == out && out - time(NULL) <= 0 && time(NULL) - out <= 1);
    cpu_set_t old, one;
    CHECK(!sched_getaffinity(0, sizeof old, &old));
    for (unsigned i = 0; i < 8; i++) {
        unsigned cpu = 99, node = 99;
        CPU_ZERO(&one);
        CPU_SET(i, &one);
        if (!CPU_ISSET(i, &old))
            continue;
        CHECK(!sched_setaffinity(0, sizeof one, &one));
        sched_yield();
        CHECK(!getcpu(&cpu, &node, NULL) && cpu == i && !node && !getcpu(NULL, NULL, NULL));
    }
    CHECK(!sched_setaffinity(0, sizeof old, &old));
    return 0;
}
#else
static int cpus(void) { return 0; }
#endif

static volatile sig_atomic_t hits;
static void hit(int sig) { hits += sig == SIGUSR1; }

// Straight to the kernel, libc would add its restorer.
static int handlers(void)
{
    struct { void (*handler)(int); unsigned long flags; void *restorer; unsigned long mask; } act = {.handler = hit};
    CHECK(!syscall(SYS_rt_sigaction, SIGUSR1, &act, NULL, 8));
    for (int i = 1; i <= 100; i++)
        CHECK(!raise(SIGUSR1) && hits == i);
    return 0;
}

static int mapped(void)
{
    unsigned long base = getauxval(AT_SYSINFO_EHDR), from, to;
    char line[256], mode[5];
    int found = 0;
    FILE *f = fopen("/proc/self/maps", "r");
    CHECK(f);
    while (fgets(line, sizeof line, f))
        if (strstr(line, "[vdso]")) {
            CHECK(sscanf(line, "%lx-%lx %4s", &from, &to, mode) == 3 && from == base && !strcmp(mode, "r-xp"));
            found++;
        }
    CHECK(!fclose(f) && found == 1);
    CHECK(mprotect((void *)base, to - base, PROT_READ | PROT_WRITE) == -1);
    int status;
    pid_t pid = fork();
    if (!pid) {
        *(volatile char *)(to - 4096) = 1; // the time itself
        _exit(0);
    }
    CHECK(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
    return 0;
}

static double each(long (*f)(clockid_t))
{
    enum { COUNT = 200000 };
    long start = slow(CLOCK_MONOTONIC);
    for (int i = 0; i < COUNT; i++)
        f(CLOCK_MONOTONIC);
    return (double)(slow(CLOCK_MONOTONIC) - start) / COUNT;
}

int main(int argc, char **argv)
{
    CHECK(getauxval(AT_SYSINFO_EHDR) && !memcmp((void *)getauxval(AT_SYSINFO_EHDR), ELFMAG, SELFMAG));
    gettime = symbol(NAME("clock_gettime"));
    timeofday = symbol(NAME("gettimeofday"));
    CHECK(gettime && timeofday && !symbol("clock_gettime"));
    CHECK(fast(CLOCK_MONOTONIC) > 0);
    if (argc == 3 && !strcmp(argv[1], "again"))
        return handlers() || fast(CLOCK_MONOTONIC) < atol(argv[2]);
    CHECK(!ordered() && !values() && !cpus() && !mapped() && !handlers());
    int status;
    pid_t pid = fork();
    if (!pid) {
        hits = 0;
        char now[32];
        snprintf(now, sizeof now, "%ld", fast(CLOCK_MONOTONIC));
        if (handlers())
            _exit(1);
        execl("/proc/self/exe", argv[0], "again", now, NULL);
        _exit(2);
    }
    CHECK(waitpid(pid, &status, 0) == pid && !status);
    printf("clock_gettime=%.0fns call=%.0fns\nvdso ok\n", each(fast), each(slow));
    return 0;
}
