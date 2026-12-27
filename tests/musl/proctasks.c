// main observes live, stopped and zombie children across directory reads.
// race reuses a slot 1000 times with a stale descriptor held past wait.
#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static char buf[4096], path[128];

static char *entry(int pid, const char *file)
{
    snprintf(path, sizeof path, "/proc/%d/%s", pid, file);
    return path;
}

static int readfile(int pid, const char *file)
{
    int fd = open(entry(pid, file), O_RDONLY);
    assert(fd >= 0);
    int n = read(fd, buf, sizeof buf - 1);
    assert(n >= 0 && !close(fd));
    buf[n] = 0;
    return n;
}

static void linkto(const char *s, const char *value)
{
    ssize_t n = readlink(s, buf, sizeof buf);
    assert(n == (ssize_t)strlen(value) && !memcmp(buf, value, n));
}

static int listed(DIR *d, int pid)
{
    struct dirent *e;
    while ((e = readdir(d)))
        if (atoi(e->d_name) == pid && e->d_type == DT_DIR)
            return 1;
    return 0;
}

static void race(void)
{
    long base = syscall(10000);
    int stale = -1;
    for (int i = 0; i < 1000; i++) {
        int pid = fork();
        if (!pid)
            _exit(0);
        assert(pid > 0);
        if (stale >= 0) {
            int n = read(stale, buf, sizeof buf);
            assert(!n || (n < 0 && errno == ESRCH));
            assert(!close(stale));
        }
        stale = open(entry(pid, "stat"), 0);
        assert(stale >= 0 && waitpid(pid, NULL, 0) == pid);
        int n = read(stale, buf, sizeof buf);
        assert(!n || (n < 0 && errno == ESRCH));
    }
    assert(!close(stale) && syscall(10000) == base);
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "kid")) {
        argv[1][0] = 'X';
        assert(!chdir("/tmp"));
        raise(SIGSTOP);
        _exit(0);
    }
    char num[32];
    sprintf(num, "%d", getpid());
    linkto("/proc/self", num);
    linkto("/dev/fd", "/proc/self/fd");
    linkto("/proc/self/exe", "/bin/proctasks");
    assert(readfile(getpid(), "status") && strstr(buf, "SigBlk:\t0000000000000000") &&
           strstr(buf, "VmRSS:") && strstr(buf, "SigCgt:") && strstr(buf, "SigIgn:") &&
           strstr(buf, "SigPnd:") && strstr(buf, "Gid:") && strstr(buf, "Uid:"));
    linkto("/proc/thread-self", num);
    struct stat st;
    assert(!stat("/proc/self/status", &st) && S_ISREG(st.st_mode) && !st.st_size && st.st_ino);
    DIR *d = opendir("/proc");
    assert(d && listed(d, getpid()) && !readdir(d));
    int gate[2];
    assert(!pipe(gate));
    int pid = fork();
    if (!pid) {
        assert(read(gate[0], buf, 1) == 1);
        assert(!close(gate[0]) && !close(gate[1]));
        char *env[] = {"KEY=hello", NULL};
        execle("/bin/proctasks", "test", "kid", NULL, env);
        _exit(2);
    }
    assert(pid > 0);
    for (int i = 0; i < 1000 && !syscall(10001, pid); i++)
        usleep(1000);
    assert(readfile(pid, "stat") && strstr(buf, ") S "));
    assert(write(gate[1], "!", 1) == 1 && !close(gate[0]) && !close(gate[1]));
    int s;
    assert(pid > 0 && waitpid(pid, &s, WUNTRACED) == pid && WIFSTOPPED(s));
    assert(listed(d, pid));
    assert(readfile(pid, "cmdline") == 9 && !memcmp(buf, "test\0kid", 9));
    assert(readfile(pid, "environ") == 10 && !memcmp(buf, "KEY=hello", 10));
    assert(readfile(pid, "auxv") == 128);
    linkto(entry(pid, "exe"), "/bin/proctasks");
    linkto(entry(pid, "cwd"), "/tmp");
    linkto(entry(pid, "root"), "/");
    assert(readfile(pid, "stat") && strstr(buf, ") T "));
    assert(!kill(pid, SIGCONT));
    for (int i = 0; i < 1000; i++) {
        assert(readfile(pid, "stat"));
        if (strstr(buf, ") Z "))
            break;
        usleep(1000);
    }
    assert(strstr(buf, ") Z "));
    rewinddir(d);
    assert(listed(d, pid) && readfile(pid, "cmdline") == 0);
    assert(waitpid(pid, &s, 0) == pid && !s);
    rewinddir(d);
    assert(!listed(d, pid) && !closedir(d));
    assert(open(entry(pid, "stat"), 0) < 0 && errno == ENOENT);
    race();
    puts("proctasks ok");
}
