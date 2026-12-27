// Embedded exec target and minimal /bin/sh fixture for system().
// Verify libc startup, argument boundaries, environment and auxiliary data.
#include <sys/auxv.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int command(const char *cmd)
{
    if (!strncmp(cmd, "echo ", 5)) return puts(cmd + 5) < 0;
    if (!strcmp(cmd, "true")) return 0;
    if (!strcmp(cmd, "false")) return 1;
    if (strncmp(cmd, "exit ", 5)) return 127;
    char *end;
    long code = strtol(cmd + 5, &end, 10);
    return end == cmd + 5 || *end ? 2 : (unsigned char)code;
}

int main(int argc, char **argv, char **env)
{
    if (getauxval(AT_PAGESZ) != 4096 || !getauxval(AT_RANDOM)) return 1;
    if (argc == 2 && !strcmp(argv[0], "program")) {
        puts("child ok");
        return 0;
    }
    if (argc == 4 && !strcmp(argv[0], "/child") && !strcmp(argv[1], "optional arg")
        && !strcmp(argv[2], "/script") && !strcmp(argv[3], "tail")) return 23;
    if (argc == 3 && !strcmp(argv[0], "sh") && !strcmp(argv[1], "-c"))
        return command(argv[2]);
    if (argc != 3 || strcmp(argv[0], "target") || strcmp(argv[1], "two words")
        || *argv[2] || argv[3] || !env[0] || strcmp(env[0], "NEW=yes")
        || env[1] || getenv("E") || getppid() != 1) return 2;
    return 42;
}
