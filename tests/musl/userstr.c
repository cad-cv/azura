// Paths and arguments are imported a page at a time. They may end right
// before a hole, must fault when they run into one and keep their limits.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE 4096

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "child")) {
        // Reached through exec below: check a page-crossing argument.
        assert(argc == 4 && strlen(argv[2]) == 3 * PAGE + 7 && !*argv[3]);
        for (int i = 0; i < 3 * PAGE + 7; i++)
            assert(argv[2][i] == 'a' + i % 23);
        return 0;
    }
    char *p = mmap(0, 6 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(p != MAP_FAILED && !munmap(p + 5 * PAGE, PAGE));
    char *end = p + 5 * PAGE;

    strcpy(end - 5, "/tmp");
    assert(!access(end - 5, F_OK));
    memcpy(end - 4, "/tmp", 4); // no terminator before the hole
    assert(access(end - 4, F_OK) == -1 && errno == EFAULT);
    assert(access(end, F_OK) == -1 && errno == EFAULT);

    // PATH_MAX includes the terminator. Split it over two pages.
    char *path = end - PATH_MAX - 100;
    memset(path, '/', PATH_MAX);
    memcpy(path + PATH_MAX - 4, "tmp", 4);
    assert(!access(path, F_OK));
    memset(path, '/', PATH_MAX + 1);
    memcpy(path + PATH_MAX - 3, "tmp", 4);
    assert(access(path, F_OK) == -1 && errno == ENAMETOOLONG);

    char *arg = end - 3 * PAGE - 8;
    for (int i = 0; i < 3 * PAGE + 7; i++)
        arg[i] = 'a' + i % 23;
    arg[3 * PAGE + 7] = 0;
    pid_t pid = fork();
    if (!pid) {
        execl("/proc/self/exe", "userstr", "child", arg, "", (char *)0);
        _exit(1);
    }
    int status;
    assert(pid > 0 && waitpid(pid, &status, 0) == pid && !status);
    arg[3 * PAGE + 7] = 'x';
    assert(execl("/proc/self/exe", "userstr", arg, (char *)0) == -1 && errno == EFAULT);

    // Leftover entropy may serve small requests, but only once each, and
    // never shortens a request of up to 256 bytes.
    unsigned char a[16], b[16], big[256];
    for (int i = 0; i < 40; i++) {
        assert(getrandom(a, 16, 0) == 16 && getrandom(b, 16, 0) == 16);
        assert(memcmp(a, b, 16));
        if (i % 8 == 3)
            assert(getrandom(big, 256, 0) == 256 && memcmp(big, big + 128, 128));
    }
    assert(!munmap(p, 5 * PAGE));
    puts("userstr ok");
    return 0;
}
