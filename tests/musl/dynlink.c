// Launch dynamic fixtures from both static harnesses. Mutate a copy
// of an executable to check failed execve leaves the caller intact.
#include <assert.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static void launch(const char *path, int code)
{
    pid_t p = fork();
    if (!p) {
        execl(path, "different", path, NULL);
        _exit(100);
    }
    int status;
    assert(p > 0 && waitpid(p, &status, 0) == p && status == code << 8);
}

static void broken(void)
{
    int src = open("/bin/dynpie", O_RDONLY);
    struct stat st;
    assert(src >= 0 && !fstat(src, &st));
    char *data = malloc(st.st_size);
    for (int i = 0; i < 12; i++) {
        assert(pread(src, data, st.st_size, 0) == st.st_size);
        Elf64_Ehdr *h = (void *)data;
        Elf64_Phdr *ph = (void *)(data + h->e_phoff), *interp = NULL, *load = NULL;
        for (int j = 0; j < h->e_phnum; j++) {
            if (ph[j].p_type == PT_INTERP)
                interp = ph + j;
            if (!load && ph[j].p_type == PT_LOAD)
                load = ph + j;
        }
        assert(interp && load);
        char *name = data + interp->p_offset;
        int error = ENOEXEC;
        switch (i) {
        case 0: name[1] = 'X'; error = ENOENT; break;
        case 1: name[interp->p_filesz - 1] = 'x'; break;
        case 2: interp->p_offset = UINT64_MAX; break;
        case 3: interp->p_filesz = 1; break;
        case 4: name[2] = 0; break;
        case 5: ph[h->e_phnum - 1] = *interp; break;
        case 6: ph[h->e_phnum - 1] = *load; break;
        case 7: load->p_memsz = UINT64_MAX; break;
        case 9: interp->p_filesz = UINT64_MAX; break;
        case 10: strcpy(name, "/bad"); interp->p_filesz = 5; error = ELIBBAD; break;
        case 11: strcpy(name, "/bin"); interp->p_filesz = 5; error = EACCES; break;
        case 8: load->p_vaddr = UINT64_MAX - 4095; break;
        }
        int fd = open("/tmp/broken", O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0755);
        assert(fd >= 0 && write(fd, data, st.st_size) == st.st_size);
        assert(execl("/tmp/broken", "broken", NULL) == -1 && errno == error);
        assert(fcntl(fd, F_GETFD) == FD_CLOEXEC && !close(fd));
    }
    assert(!unlink("/tmp/broken") && !close(src));
    free(data);
}

static void mapping(void)
{
    int fd = open("/tmp/text", O_CREAT | O_TRUNC | O_RDWR, 0600);
#ifdef __x86_64__
    unsigned code[] = {0x00002ab8, 0x0000c300}; // mov $42, %eax; ret
#else
    unsigned code[] = {0x52800540, 0xd65f03c0}; // mov w0, #42; ret
#endif
    assert(fd >= 0 && pwrite(fd, code, sizeof code, 4096) == sizeof code);
    char *base = mmap(NULL, 3*4096, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(base != MAP_FAILED);
    base[0] = 1;
    base[8192] = 2;
    char *mid = base + 4096;
    assert(mmap(mid, 4096, 5, MAP_PRIVATE | MAP_FIXED, fd, 4096) == mid);
    assert(((int (*)(void))mid)() == 42 && !mid[4095]);
    assert(!mprotect(mid, 4096, 3));
    pid_t p = fork();
    if (!p) {
        mid[0] = 0;
        _exit(mid[0]);
    }
    int s;
    assert(p > 0 && waitpid(p, &s, 0) == p && !s && !memcmp(mid, code, sizeof code));
    assert(base[0] == 1 && base[8192] == 2 && !munmap(base, 3*4096));
    // Split a file mapping, then grow the file into the right fragment.
    base = mmap(NULL, 3*4096, 1, MAP_PRIVATE, fd, 0);
    assert(base != MAP_FAILED);
    assert(mmap(base + 4096, 4096, 3, MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, -1, 0)
           == base + 4096);
    assert(pwrite(fd, "R", 1, 8192) == 1);
    assert(!base[4096] && base[8192] == 'R');
    assert(!munmap(base, 3*4096) && !close(fd) && !unlink("/tmp/text"));
}

int main(void)
{
    assert((syscall(SYS_membarrier, 0, 0) & 24) == 24);
    assert(syscall(SYS_membarrier, 8, 0) == -1 && errno == EPERM);
    assert(!syscall(SYS_membarrier, 16, 0) && !syscall(SYS_membarrier, 8, 0));
    broken();
    mapping();
    launch("/bin/dynhello", 0);
    launch("/bin/dynpie", 0);
    launch("/bin/dynapp", 0);
    launch("/bin/dynmissing", 127);
    puts("dynlink ok");
    return 0;
}
