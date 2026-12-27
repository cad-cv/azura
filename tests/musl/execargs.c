// Exercise execve limits and script expansion. The interpreter compares
// both proc snapshots with its entry vectors across uneven read boundaries.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("execargs line %d errno %d\n", __LINE__, errno); return 1; } } while (0)
enum { N = 4096, LEN = 131072 };
static char large[LEN + 1], *args[N + 1], *env[N + 1];

static int verify(const char *name, char **v)
{
    char path[64], buf[3001];
    snprintf(path, sizeof path, "/proc/%d/%s", getpid(), name);
    int fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    size_t pos = 0;
    ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0)
        for (int i = 0; i < n; i++) {
            CHECK(*v && buf[i] == (*v)[pos++]);
            if (!buf[i]) {
                v++;
                pos = 0;
            }
        }
    CHECK(!n && !*v && !close(fd));
    return 0;
}

int main(int argc, char **argv, char **envp)
{
    if (argc == N + 2) {
        CHECK(!unlink("/tmp/big"));
        CHECK(!strcmp(argv[0], "/bin/execargs") && !strcmp(argv[1], "opt"));
        CHECK(!strcmp(argv[2], "/tmp/big") && !strcmp(argv[N + 1], "tail"));
        CHECK(strlen(argv[3]) == LEN - 1 && argv[3][LEN - 2] == 'x');
        for (int i = 0; i < N; i++)
            CHECK(envp[i] && !strcmp(envp[i], "KEY=value"));
        CHECK(!envp[N] && !verify("cmdline", argv) && !verify("environ", envp));
        puts("execargs ok");
        return 0;
    }
    memset(large, 'x', LEN);
    args[0] = large;
    CHECK(execve("/bin/execargs", args, env) == -1 && errno == E2BIG);
    CHECK(execve("/script", args, env) == -1 && errno == E2BIG);
    large[LEN - 1] = 0;
    args[1] = (char *)1;
    CHECK(execve("/bin/execargs", args, env) == -1 && errno == EFAULT);
    for (int i = 0; i < 16; i++)
        args[i] = large;
    CHECK(execve("/bin/execargs", args, env) == -1 && errno == E2BIG);
    for (int i = 0; i < N; i++) {
        args[i] = i && i < 15 ? large : "tail";
        env[i] = "KEY=value";
    }
    int fd = open("/tmp/big", O_CREAT | O_WRONLY, 0755);
    const char script[] = "#!/bin/execargs opt\n";
    CHECK(fd >= 0 && write(fd, script, sizeof script - 1) == sizeof script - 1 && !close(fd));
    execve("/tmp/big", args, env);
    perror("execargs");
    return 1;
}
