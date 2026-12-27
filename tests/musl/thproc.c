// Inspect per-thread identities, signal masks and accounting while live.
// Check directory membership and group totals again after join.
#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

static atomic_int tid, finish;
static long cost;
static char buf[2048];

static long usage(int who)
{
    struct rusage u;
    assert(!getrusage(who, &u));
    return (u.ru_utime.tv_sec+u.ru_stime.tv_sec)*1000000L +
           u.ru_utime.tv_usec + u.ru_stime.tv_usec;
}

static void load(const char *file)
{
    int f = open(file, O_RDONLY);
    assert(f >= 0);
    int n = read(f, buf, sizeof buf - 1);
    assert(n > 0);
    buf[n] = 0;
    close(f);
}

static void inspect(int id, const char *file)
{
    char path[100];
    snprintf(path, sizeof path, "/proc/%d/task/%d/%s", getpid(), id, file);
    load(path);
}

static void *worker(void *arg)
{
    char path[64], name[16];
    int id = syscall(SYS_gettid);
    assert(!prctl(PR_SET_NAME, "inspector"));
    assert(!prctl(PR_GET_NAME, name) && !strcmp(name, "inspector"));
    snprintf(path, sizeof path, "%d/task/%d", getpid(), id);
    int n = readlink("/proc/thread-self", buf, sizeof buf);
    assert(n == (int)strlen(path) && !memcmp(path, buf, n));
    load("/proc/thread-self/comm");
    assert(!strcmp(buf, "inspector\n"));
    while (usage(RUSAGE_THREAD) < 20000) syscall(SYS_gettid);
    cost = usage(RUSAGE_THREAD);
    tid = id;
    while (!finish) sched_yield();
    return arg;
}

static void listing(int live)
{
    DIR *dir = opendir("/proc/self/task");
    assert(dir);
    int found = 0;
    struct dirent *d;
    while ((d = readdir(dir))) {
        if (*d->d_name == '.') continue;
        int id = atoi(d->d_name);
        assert(id == getpid() || (live && id == tid));
        found++;
    }
    closedir(dir);
    assert(found == 1 + live);
    load("/proc/self/stat");
    char *p = strrchr(buf, ')');
    assert(p);
    for (int field = 3; field <= 20; field++) {
        p = strchr(p, ' ');
        assert(p);
        p++;
    }
    assert(atoi(p) == found);
    load("/proc/self/status");
    assert(strstr(buf, live ? "Threads:\t2\n" : "Threads:\t1\n"));
}

static void *park(void *arg)
{
    (void)arg;
    for (;;) pause();
    return NULL;
}

// Realtime signals expose duplicates that standard signals would coalesce.
static void broadcast(void)
{
    int a[2], b[2], status;
    assert(!pipe(a) && !pipe(b));
    pid_t p = fork();
    assert(p >= 0);
    char c;
    if (!p) {
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, SIGRTMIN);
        assert(!pthread_sigmask(SIG_BLOCK, &set, NULL));
        assert(!setpgid(0, 0));
        pthread_t t;
        assert(!pthread_create(&t, NULL, park, NULL));
        assert(write(a[1], "r", 1) == 1);
        assert(read(b[0], &c, 1) == 1);
        struct timespec zero = {0};
        for (int i = 0; i < 2; i++)
            assert(sigtimedwait(&set, NULL, &zero) == SIGRTMIN);
        assert(sigtimedwait(&set, NULL, &zero) == -1 && errno == EAGAIN);
        _exit(0);
    }
    assert(read(a[0], &c, 1) == 1);
    assert(!kill(-1, SIGRTMIN) && !kill(-p, SIGRTMIN));
    assert(write(b[1], "x", 1) == 1);
    assert(waitpid(p, &status, 0) == p && !status);
}

int main(void)
{
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigaddset(&set, SIGUSR2);
    assert(!pthread_sigmask(SIG_BLOCK, &set, NULL));
    assert(!prctl(PR_SET_NAME, "original"));
    pthread_t t;
    listing(0);
    assert(!pthread_create(&t, NULL, worker, NULL));
    while (!tid) sched_yield();
    assert(!kill(getpid(), SIGUSR1));
    assert(!syscall(SYS_tkill, tid, SIGUSR2));
    listing(1);
    assert(strstr(buf, "SigPnd:\t0000000000000000"));
    inspect(tid, "status");
    char ids[64];
    snprintf(ids, sizeof ids, "Tgid:\t%d\nPid:\t%d\n", getpid(), tid);
    assert(strstr(buf, ids) && strstr(buf, "Threads:\t2\n"));
    assert(strstr(buf, "SigPnd:\t0000000000000800"));
    assert(strstr(buf, "ShdPnd:\t0000000000000200"));
    inspect(tid, "stat");
    assert(atoi(buf) == tid && strstr(buf, "(inspector)"));
    inspect(tid, "comm");
    assert(!strcmp(buf, "inspector\n"));
    inspect(tid, "cmdline");
    assert(!strcmp(buf, "program"));
    load("/proc/self/comm");
    assert(!strcmp(buf, "original\n"));
    long own = usage(RUSAGE_THREAD);
    assert(usage(RUSAGE_SELF) >= own + cost);
    finish = 1;
    assert(!pthread_join(t, NULL));
    assert(usage(RUSAGE_SELF) >= own + cost);
    listing(0);
    broadcast();
    puts("thproc ok");
}
