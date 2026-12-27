// Verify the initial stack through libc and ELF program headers.
#include <sys/auxv.h>
#include <elf.h>
#include <string.h>
#include <stdio.h>
extern void _start(void);
int main(int argc, char **argv, char **env)
{
    Elf64_Phdr *p = (void *)getauxval(AT_PHDR);
    if (argc != 2 || strcmp(argv[0], "program") || strcmp(argv[1], "argument") ||
        argv[2] || strcmp(env[0], "E=test") || env[1] ||
        getauxval(AT_PAGESZ) != 4096 || getauxval(AT_ENTRY) != (unsigned long)_start ||
        !getauxval(AT_RANDOM) || getauxval(AT_PHENT) != sizeof *p) return 1;
    for (unsigned i = 0; i < getauxval(AT_PHNUM); i++)
        if (p[i].p_type == PT_LOAD && (p[i].p_flags & PF_X)) {
            puts("args env auxv ok");
            return 0;
        }
    return 2;
}
