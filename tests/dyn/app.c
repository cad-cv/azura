// Test dependency relocation, TLS, RELRO, dlopen and fork/exec.
// Checks the shared object's state before and after a worker.
#include <assert.h>
#include <sys/auxv.h>
#include <elf.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern int *counter(void);
extern int check_bss(void);

static void *worker(void *parent)
{
    assert(counter() != parent && ++*counter() == 42);
    return NULL;
}

// Check the actual GNU_RELRO address after ld.so has relocated the PIE.
static void relro(char *maps)
{
    Elf64_Phdr *ph = (void *)getauxval(AT_PHDR);
    unsigned long base = (unsigned long)ph - sizeof(Elf64_Ehdr);
    for (unsigned i = 0; i < getauxval(AT_PHNUM); i++) {
        if (ph[i].p_type != PT_GNU_RELRO)
            continue;
        unsigned long addr = base + ph[i].p_vaddr;
        for (char *line = strtok(maps, "\n"); line; line = strtok(NULL, "\n")) {
            unsigned long lo, hi;
            char mode[5];
            assert(sscanf(line, "%lx-%lx %4s", &lo, &hi, mode) == 3);
            if (lo <= addr && addr < hi) {
                assert(!strcmp(mode, "r--p") && strstr(line, "/bin/dynapp"));
                return;
            }
        }
    }
    assert(0);
}

int main(void)
{
    assert(check_bss() && ++*counter() == 42);
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, worker, counter()));
    assert(!pthread_join(thread, NULL) && *counter() == 42);
    void *lib = dlopen("plugin.so", RTLD_NOW);
    assert(lib);
    int (*answer)(void) = dlsym(lib, "answer");
    assert(answer && answer() == 42);
    char maps[16384] = {0};
    FILE *f = fopen("/proc/self/maps", "r");
    assert(f && fread(maps, 1, sizeof maps - 1, f) && !fclose(f));
#ifdef __x86_64__
    assert(strstr(maps, "/bin/dynapp") && strstr(maps, "/lib/ld-musl-x86_64.so.1"));
#else
    assert(strstr(maps, "/bin/dynapp") && strstr(maps, "/lib/ld-musl-aarch64.so.1"));
#endif
    assert(strstr(maps, "/lib/libdep.so") && strstr(maps, "/lib/plugin.so"));
    relro(maps);
    assert(!dlclose(lib));
    pid_t pid = fork();
    if (!pid) {
        *counter() = 99;
        execl("/bin/dynpie", "other", "/bin/dynpie", NULL);
        _exit(1);
    }
    int status;
    assert(pid > 0 && waitpid(pid, &status, 0) == pid && !status && *counter() == 42);
    return 0;
}
