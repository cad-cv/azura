// Run the same startup checks in ET_EXEC and ET_DYN programs.
// Verify the kernel's original program headers and interpreter base.
#include <assert.h>
#include <elf.h>
#include <stdio.h>
#include <string.h>
#include <sys/auxv.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    assert(argc == 2);
    Elf64_Phdr *p = (void *)getauxval(AT_PHDR);
    Elf64_Ehdr *h = (void *)((char *)p - sizeof *h);
    Elf64_Ehdr *ld = (void *)getauxval(AT_BASE);
    assert(ld && !memcmp(ld, ELFMAG, SELFMAG) && ld != h);
    assert(!memcmp(h, ELFMAG, SELFMAG) && h->e_phoff == sizeof *h);
    assert(h->e_type == EXPECT_TYPE && getauxval(AT_PHENT) == sizeof *p);
    assert(getauxval(AT_PHNUM) == h->e_phnum);
    assert(getauxval(AT_ENTRY) == h->e_entry + (EXPECT_TYPE == ET_DYN ? (unsigned long)h : 0));
    assert(getauxval(AT_PAGESZ) == 4096 && !getauxval(AT_SECURE));
    assert((getauxval(AT_HWCAP) & 3) == 3);
    assert(memcmp((void *)getauxval(AT_RANDOM), (char[16]){0}, 16));
    assert(!strcmp((char *)getauxval(AT_EXECFN), argv[1]));
    char path[128] = {0};
    assert(readlink("/proc/self/exe", path, sizeof path - 1) > 0 && !strcmp(path, argv[1]));
    puts(EXPECT_TYPE == ET_EXEC ? "hello dynamic" : "hello PIE");
    return 0;
}
