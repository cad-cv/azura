// Compare socket inode identity through fstat, proc links and /proc/net/unix.
// Check description lifetime across dup, CLOEXEC and exec inheritance.
#include "unix.h"

static int listed(ino_t ino)
{
    FILE *f = fopen("/proc/net/unix", "r");
    char line[256], pattern[64];
    assert(f && fgets(line, sizeof line, f) && strstr(line, "Inode"));
    snprintf(pattern, sizeof pattern, " %lu @a@b\n", (unsigned long)ino);
    int found = 0;
    while (fgets(line, sizeof line, f))
        found += !!strstr(line, pattern);
    fclose(f);
    return found;
}

int main(int argc, char **argv)
{
    struct stat st;
    if (argc == 3) {
        FAIL(fstat(atoi(argv[1]), &st), EBADF);
        assert(!fstat(atoi(argv[2]), &st) && S_ISSOCK(st.st_mode));
        return 0;
    }
    int s = endpoint(SOCK_STREAM | SOCK_CLOEXEC);
    struct sockaddr_un n = ABSTRACT;
    assert(!bind(s, SA(n), 6));
    assert(!fstat(s, &st) && S_ISSOCK(st.st_mode));
    ino_t ino = st.st_ino;
    char path[64], name[64], link[64] = {0};
    snprintf(path, sizeof path, "/proc/%d/fd/%d", getpid(), s);
    snprintf(name, sizeof name, "socket:[%lu]", (unsigned long)ino);
    assert(readlink(path, link, sizeof link) == (long)strlen(name) && !strcmp(link, name));
    assert(!stat(path, &st) && S_ISSOCK(st.st_mode) && st.st_ino == ino);
    assert(listed(ino) == 1);
    int d = dup(s);
    assert(d >= 0 && dup3(d, 40, O_CLOEXEC) == 40);
    assert(fcntl(s, F_GETFD) == FD_CLOEXEC && !fcntl(d, F_GETFD));
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        snprintf(name, sizeof name, "%d", s);
        snprintf(link, sizeof link, "%d", d);
        execl("/bin/sockproc", "sockproc", name, link, (char *)NULL);
        _exit(1);
    }
    reap(child);
    close(40);
    close(s);
    assert(listed(ino) == 1);
    close(d);
    assert(!listed(ino));
    puts("sockproc ok");
}
