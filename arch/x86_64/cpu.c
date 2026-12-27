// cpu_setup gives a CPU its descriptor tables, system call entry and user
// features. The idle stack of struct cpu also serves the exceptions that must
// not trust the current one, each at its own depth.
#include <kernel/smp.h>
#include <kernel/boot.h>
#include <kernel/vdso.h>
#include "boot.h"

struct gate { uint16_t low, cs; uint8_t ist, type; uint16_t middle; uint32_t high, zero; };
static struct gate idt[256] __attribute__((aligned(16)));
static char trap_stacks[2][PAGE_SIZE] __attribute__((aligned(16))); // of the boot CPU
enum { IST_FATAL = 1, IST_DEBUG };
#define STAR 0xc0000081
#define LSTAR 0xc0000082
#define SFMASK 0xc0000084
#define GS_BASE 0xc0000101
#define KERNEL_GS_BASE 0xc0000102
#define TSC_AUX 0xc0000103

static void idt_fill(void)
{
    extern char vectors[]; // entry.S, 16 bytes each
    for (unsigned i = 0; i < 256; i++) {
        uintptr_t to = (uintptr_t)vectors + 16 * i;
        unsigned ist = i == 2 || i == 8 || i == 18 ? IST_FATAL : i == 1 ? IST_DEBUG : 0;
        idt[i] = (struct gate){to, KERNEL_CS, ist, i == 3 || i == 4 ? 0xee : 0x8e, to >> 16, to >> 32, 0};
    }
}

static void require(bool there, const char *what)
{
    if (there)
        return;
    serial_init();
    console_bind(&serial_console);
    print("This CPU lacks ");
    panic(what);
}

// Leaf 1, once: exec asks for it, and in a guest every CPUID goes to the host,
// which took a third of the time of an exec.
static const struct cpuid *basic(void)
{
    static struct cpuid known;
    if (!known.a)
        known = cpuid(1, 0);
    return &known;
}

unsigned hwcap_value(void)
{
    return basic()->d;
}

unsigned cpu_avx;

// What another CPU needs before it starts.
bool cpu_prepare(struct cpu *c)
{
    if (!mmu_prepare(c))
        return false;
    for (unsigned i = 0; i < 2; i++) {
        uintptr_t pa = alloc_pages(1);
        if (!pa)
            return false;
        c->arch.tss.ist[i] = (uintptr_t)direct(pa) + PAGE_SIZE;
    }
    return true;
}

void cpu_setup(struct cpu *c)
{
    extern char syscall_entry[];
    unsigned id = c - cpus;
    struct arch_cpu *a = &c->arch;
    a->self = c;
    for (unsigned i = 0; !id && i < 2; i++)
        a->tss.ist[i] = (uintptr_t)trap_stacks[i] + PAGE_SIZE;
    a->tss.iomap = sizeof a->tss;
    uintptr_t tss = (uintptr_t)&a->tss;
    a->gdt[KERNEL_CS / 8] = 0x00af9b000000ffff;
    a->gdt[KERNEL_DS / 8] = 0x00cf93000000ffff;
    a->gdt[USER_DS / 8] = 0x00cff3000000ffff;
    a->gdt[USER_CS / 8] = 0x00affb000000ffff;
    a->gdt[7] = (sizeof a->tss - 1) | (tss & 0xffffff) << 16 | 0x89UL << 40 | (tss >> 24 & 0xff) << 56;
    a->gdt[8] = tss >> 32;
    if (!id)
        idt_fill();
    struct { uint16_t limit; uint64_t base; } __attribute__((packed))
        gdtr = {sizeof a->gdt - 1, (uintptr_t)a->gdt}, idtr = {sizeof idt - 1, (uintptr_t)idt};
    asm volatile("lgdt %0\n lidt %1\n"
                 "pushq %2\n leaq 1f(%%rip), %%rax\n pushq %%rax\n lretq\n"
                 "1: mov %3, %%ds\n mov %3, %%es\n mov %3, %%ss\n mov %4, %%fs\n mov %4, %%gs\n ltr %w5"
                 :: "m"(gdtr), "m"(idtr), "i"(KERNEL_CS), "r"(KERNEL_DS), "r"(0), "r"(7 * 8) : "rax", "memory");
    wrmsr(GS_BASE, (uintptr_t)c);
    wrmsr(KERNEL_GS_BASE, 0);
    struct cpuid one = cpuid(1, 0), seven = cpuid(7, 0), more = cpuid(0x80000001, 0);
    require(seven.b & 1, "FSGSBASE");
    require(one.c >> 20 & 1, "SSE4.2");
    require(one.c >> 26 & 1, "XSAVE");
    require(more.d >> 26 & 1, "1 GiB pages");
    wrmsr(0xc0000080, rdmsr(0xc0000080) | 1 << 11 | 1); // NXE and SCE
    wrmsr(STAR, 0x23UL << 48 | (uint64_t)KERNEL_CS << 32);
    wrmsr(LSTAR, (uintptr_t)syscall_entry);
    if (more.d >> 27 & 1) { // RDTSCP, for getcpu of the vDSO
        wrmsr(TSC_AUX, id);
        vdso_page.data.rdtscp = 1;
    }
    wrmsr(SFMASK, 0x57700 | SINGLE_STEP); // also IF, DF, NT, IOPL, RF and AC
    uint64_t cr0, cr4;
    asm volatile("mov %%cr0, %0\n mov %%cr4, %1" : "=r"(cr0), "=r"(cr4));
    // MP, NE, WP and AM on, EM and TS off. OSFXSR, OSXMMEXCPT, FSGSBASE and
    // OSXSAVE. XCR0 lets programs use what struct xstate has room for, so no AVX-512.
    asm volatile("mov %0, %%cr0" :: "r"((cr0 & ~0xcUL) | 1UL << 18 | 1UL << 16 | 0x22) : "memory");
    asm volatile("mov %0, %%cr4" :: "r"(cr4 | 3UL << 9 | 1UL << 16 | 1UL << 18) : "memory");
    unsigned avx = one.c >> 28 & 1;
    asm volatile("xsetbv" :: "c"(0), "a"(avx ? 7 : 3), "d"(0));
    if (avx)
        asm volatile("vzeroupper");
    cpu_avx = avx ? 1 + (cpuid(13, 1).a >> 2 & 1) : 0;
    asm volatile("fninit");
}

bool cpu_random(void *to, size_t size)
{
    if (!(basic()->c >> 30 & 1))
        return false;
    for (uint64_t *p = to; size >= sizeof *p; size -= sizeof *p, p++) {
        unsigned tries = 0;
        uint8_t good;
        do // Intel asks for ten
            asm volatile("rdrand %0\n setc %1" : "=r"(*p), "=qm"(good) :: "cc");
        while (!good && ++tries < 10);
        if (!good)
            return false;
    }
    return true;
}
