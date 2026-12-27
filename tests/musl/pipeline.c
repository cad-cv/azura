// Build a three-stage exec pipeline, then exercise shell output
// capture through musl's popen and system implementations.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int stage(int i)
{
    assert(fcntl(20, F_GETFD) == -1 && errno == EBADF && !fcntl(21, F_GETFD));
    assert(!close(21));
    char buf[8];
    if (i) {
        assert(read(0, buf, sizeof buf) == 5);
        assert(!memcmp(buf, i == 1 ? "hello" : "HELLO", 5));
        assert(read(0, buf, 1) == 0);
    }
    if (i < 2)
        assert(write(1, i ? "HELLO" : "hello", 5) == 5);
    return 10 + i;
}

int main(int argc, char **argv, char **env)
{
    if (argc == 1)
        return stage(argv[0][0] - '0');
    int p[2][2], pid[3], status;
    assert(!pipe(p[0]) && !pipe(p[1]));
    for (int i = 0; i < 3; i++) {
        pid[i] = fork();
        assert(pid[i] >= 0);
        if (!pid[i]) {
            if (i)
                assert(dup3(p[i - 1][0], 0, 0) == 0);
            if (i < 2)
                assert(dup3(p[i][1], 1, 0) == 1);
            assert(dup3(p[0][1], 20, O_CLOEXEC) == 20);
            assert(dup3(2, 21, 0) == 21);
            for (int j = 0; j < 2; j++)
                assert(!close(p[j][0]) && !close(p[j][1]));
            char name[] = {'0' + i, 0};
            char *args[] = {name, NULL};
            execve("/bin/pipeline", args, env);
            _exit(127);
        }
    }
    for (int i = 0; i < 2; i++)
        assert(!close(p[i][0]) && !close(p[i][1]));
    for (int i = 0; i < 3; i++)
        assert(wait4(pid[i], &status, 0, NULL) == pid[i] && status == (10 + i) * 256);
    char buf[32];
    FILE *fp = popen("echo popen", "r");
    assert(fp && fgets(buf, sizeof buf, fp) && !strcmp(buf, "popen\n"));
    assert(fgetc(fp) == EOF && !pclose(fp));
    int saved = dup(1);
    assert(saved >= 0 && !pipe(p[0]) && dup3(p[0][1], 1, 0) == 1 && !close(p[0][1]));
    assert(!system("echo system") && dup3(saved, 1, 0) == 1 && !close(saved));
    assert(read(p[0][0], buf, sizeof buf) == 7 && !memcmp(buf, "system\n", 7));
    assert(!read(p[0][0], buf, 1) && !close(p[0][0]));
    puts("pipeline ok");
}
