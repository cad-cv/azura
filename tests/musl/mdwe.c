// PR_SET_MDWE: memory that was not executable from the start never gets
// executable. The bit cannot be taken back, fork and exec keep it.
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <unistd.h>

#define SET 65
#define GET 66
#define ANON (MAP_PRIVATE | MAP_ANONYMOUS)
#define CHECK(x) do { if (!(x)) { printf("mdwe line %d errno=%d\n", __LINE__, errno); _exit(1); } } while (0)
#define FAILS(x, e) CHECK((errno = 0, (long)(x) == -1) && errno == (e))
static int get(void) { return prctl(GET, 0, 0, 0, 0); }
static int set(long bits) { return prctl(SET, bits, 0, 0, 0); }

static void refused(void)
{
    FAILS(mmap(NULL, 4096, 7, ANON, -1, 0), EACCES);
    char *p = mmap(NULL, 8192, 3, ANON, -1, 0), *x = mmap(NULL, 4096, 5, ANON, -1, 0);
    CHECK(p != MAP_FAILED && x != MAP_FAILED);
    FAILS(mprotect(p, 4096, 5), EACCES);
    CHECK(!mprotect(p, 4096, 1));
    FAILS(mprotect(p, 4096, 5), EACCES);
    FAILS(mprotect(x, 4096, 7), EACCES);
    CHECK(!mprotect(x, 4096, 5) && !mprotect(x, 4096, 1));
    FAILS(mprotect(x, 4096, 5), EACCES);
    int id = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0700);
    FAILS(shmat(id, NULL, SHM_EXEC), EACCES);
    CHECK(id >= 0 && !shmctl(id, IPC_RMID, NULL) && !munmap(p, 8192) && !munmap(x, 4096));
}

static int run(long bits, const char *expect)
{
    int status, pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(!set(bits) && get() == bits && !set(bits));
        FAILS(set(bits ^ 2), EPERM);
        FAILS(set(0), EPERM);
        refused();
        int kid = fork();
        if (!kid)
            _exit(get());
        CHECK(waitpid(kid, &status, 0) == kid && WEXITSTATUS(status) == atoi(expect));
        execl("/proc/self/exe", "mdwe", expect, NULL);
        _exit(9);
    }
    CHECK(waitpid(pid, &status, 0) == pid);
    return status;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strlen(argv[1]) == 1) {
        CHECK(get() == atoi(argv[1]));
        if (get())
            refused();
        return 0;
    }
    CHECK(!get() && !set(0));
    FAILS(set(2), EINVAL);
    FAILS(set(4), EINVAL);
    FAILS(prctl(SET, 1, 1, 0, 0), EINVAL);
    FAILS(prctl(GET, 1, 0, 0, 0), EINVAL);
    CHECK(!run(1, "1") && !run(3, "0") && !get());
    char *p = mmap(NULL, 4096, 3, ANON, -1, 0); // still allowed here
    CHECK(p != MAP_FAILED && !mprotect(p, 4096, 5) && !munmap(p, 4096));
    puts("mdwe ok");
    return 0;
}
