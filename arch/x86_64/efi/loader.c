// UEFI application that carries kernel.elf. efi_main puts the segments and struct
// boot_info together in whatever memory is free, ends the boot services and lets
// jump.S copy them to their physical addresses, where firmware may have had
// something until then. The command line comes from the firmware or, on a disk
// that boots by itself, from \EFI\BOOT\cmdline.txt beside it.
#include "../boot.h"

typedef uint16_t c16;
#define EFI __attribute__((ms_abi))
struct guid { uint32_t a; uint16_t b, c; uint8_t d[8]; };
struct descriptor { uint32_t type, pad; uint64_t base, virtual, pages, attribute; };
struct services { // EFI_BOOT_SERVICES up to what is used here
    char header[24];
    void *tpl[2];
    uint64_t (EFI *allocate_pages)(unsigned how, unsigned type, size_t pages, uint64_t *at);
    void *free_pages;
    uint64_t (EFI *get_map)(size_t *size, void *map, size_t *key, size_t *each, uint32_t *version);
    void *pool[2], *events[6], *protocols[3];
    uint64_t (EFI *handle_protocol)(void *handle, const struct guid *, void **interface);
    void *others[9];
    uint64_t (EFI *exit)(void *image, size_t key);
};
struct text { void *reset; uint64_t (EFI *print)(struct text *, const c16 *); };
struct system {
    char header[24];
    c16 *vendor;
    uint32_t revision;
    void *in_handle, *in, *out_handle;
    struct text *out;
    void *error_handle, *error, *runtime;
    struct services *boot;
    size_t tables;
    struct { struct guid id; void *table; } *table;
};
struct image { uint32_t revision; void *parent, *system, *device, *path, *reserved; uint32_t options_size; c16 *options; };
struct file {
    uint64_t revision;
    uint64_t (EFI *open)(struct file *, struct file **, const c16 *name, uint64_t mode, uint64_t attributes);
    void *others[2];
    uint64_t (EFI *read)(struct file *, size_t *size, void *);
};
struct volume { uint64_t revision; uint64_t (EFI *open)(struct volume *, struct file **); };
_Static_assert(offsetof(struct services, handle_protocol) == 152 && offsetof(struct services, exit) == 232 &&
               offsetof(struct system, boot) == 96, "UEFI tables");

struct elf { char id[16]; uint16_t type, machine; uint32_t version; uint64_t entry, phoff, shoff; uint32_t flags;
             uint16_t size, phsize, phnum; };
struct segment { uint32_t type, flags; uint64_t offset, va, pa, filesz, memsz, align; };
extern const char kernel_elf[], jump_start[], jump_end[];
typedef void jump(uint64_t from, uint64_t to, size_t size, uint64_t entry, uint64_t table, uint64_t stack);
#define PAGE 4096UL
#define SPARE 9 // pages behind the image: jump.S, its stack and seven of tables
static char map[512 << 10] __attribute__((aligned(16))); // large machines have long maps

static void copy(void *to, const void *from, size_t n)
{
    asm volatile("rep movsb" : "+D"(to), "+S"(from), "+c"(n) :: "memory");
}

static void clear(void *to, size_t n)
{
    asm volatile("rep stosb" : "+D"(to), "+c"(n) : "a"(0) : "memory");
}

static bool equal(const struct guid *a, const struct guid *b)
{
    const uint64_t *x = (const void *)a, *y = (const void *)b;
    return x[0] == y[0] && x[1] == y[1];
}

static uint64_t fail(struct system *st, const c16 *what)
{
    st->out->print(st->out, u"Azura loader: ");
    st->out->print(st->out, what);
    st->out->print(st->out, u"\r\n");
    return 1ULL << 63 | 1;
}

static void command_line(struct boot_info *info, const struct image *image)
{
    size_t n = image->options_size / 2;
    // Boot entries carry other data here. Text is ASCII up to a terminator.
    while (info->command_length < n && info->command_length < sizeof info->command - 1) {
        c16 c = image->options[info->command_length];
        if (!c || c > 126)
            break;
        info->command[info->command_length++] = c;
    }
}

static void command_file(struct boot_info *info, const struct image *image, struct services *bs)
{
    static const struct guid files = {0x964e5b22, 0x6459, 0x11d2, {0x8e, 0x39, 0, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
    struct volume *volume;
    struct file *root, *file;
    size_t size = sizeof info->command - 1;
    if (bs->handle_protocol(image->device, &files, (void **)&volume) || volume->open(volume, &root) ||
        root->open(root, &file, u"\\EFI\\BOOT\\cmdline.txt", 1, 0) || file->read(file, &size, info->command))
        return;
    while (info->command_length < size && info->command[info->command_length] >= ' ')
        info->command_length++;
    clear(info->command + info->command_length, sizeof info->command - info->command_length);
}

// Sorted by address. Only their order and neighbours matter to the kernel.
static void ranges(struct boot_info *info, size_t size, size_t each)
{
    for (size_t at = 0; at + each <= size; at += each) {
        const struct descriptor *d = (const void *)(map + at);
        unsigned i = info->ranges;
        if (i == sizeof info->range / sizeof *info->range)
            break;
        for (; i && info->range[i - 1].base > d->base; i--)
            info->range[i] = info->range[i - 1];
        info->range[i] = (struct memory_range){d->base, d->pages << 12, d->type, 0};
        info->ranges++;
    }
}

// The first 4 GiB in large pages and, if the CPU can, the rest of 512 GiB.
static uint64_t tables(uint64_t at)
{
    uint64_t *t = (void *)at;
    uint32_t a = 0x80000001, b, c = 0, d;
    asm volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    clear(t, 7 * PAGE);
    t[0] = (at + PAGE) | 3;
    for (uint64_t i = 0; i < 512; i++) {
        if (i < 4)
            t[512 + i] = (at + (2 + i) * PAGE) | 3;
        else if (d >> 26 & 1)
            t[512 + i] = i << 30 | 0x83;
    }
    for (uint64_t i = 0; i < 2048; i++)
        t[1024 + i] = i << 21 | 0x83;
    t[6 * 512] = at | 3; // a fifth level, only for tests
    return at;
}

// Will the kernel's own place be free without the firmware?
static bool vacant(size_t size, size_t each, uint64_t from, uint64_t to)
{
    uint64_t found = 0;
    for (size_t at = 0; at + each <= size; at += each) {
        const struct descriptor *d = (const void *)(map + at);
        struct memory_range r = {d->base, d->pages << 12, d->type, 0};
        uint64_t low = r.base > from ? r.base : from, high = r.base + r.size < to ? r.base + r.size : to;
        if (low < high && range_usable(&r))
            found += high - low;
    }
    return found == to - from;
}

EFI uint64_t efi_main(void *handle, struct system *st)
{
    static const struct guid loaded = {0x5b1b31a1, 0x9562, 0x11d2, {0x8e, 0x3f, 0, 0xa0, 0xc9, 0x69, 0x72, 0x3b}},
        acpi2 = {0x8868e871, 0xe4f1, 0x11d3, {0xbc, 0x22, 0, 0x80, 0xc7, 0x3c, 0x88, 0x81}},
        acpi1 = {0xeb9d2d30, 0x2d88, 0x11d3, {0x9a, 0x16, 0, 0x90, 0x27, 0x3f, 0xc1, 0x4d}};
    struct services *bs = st->boot;
    const struct elf *elf = (const void *)kernel_elf;
    const struct segment *s = (const void *)(kernel_elf + elf->phoff);
    uint64_t end = KERNEL_PA, filled = KERNEL_PA, base = UINT32_MAX;
    for (unsigned i = 0; i < elf->phnum; i++)
        if (s[i].type == 1) {
            end = s[i].pa + s[i].memsz > end ? s[i].pa + s[i].memsz : end;
            filled = s[i].pa + s[i].filesz > filled ? s[i].pa + s[i].filesz : filled;
        }
    end = (end + PAGE - 1) & ~(PAGE - 1);
    filled = (filled + PAGE - 1) & ~(PAGE - 1);
    size_t length = filled - BOOT_INFO_PA; // _start clears what comes after
#ifdef LOADER_TEST // firmware that has something there
    uint64_t taken = KERNEL_PA;
    if (bs->allocate_pages(2, 4, 16, &taken))
        return fail(st, u"test: cannot occupy the place");
#endif
    // As high as possible below 4 GiB, so not where the kernel goes.
    if (bs->allocate_pages(1, 2, length / PAGE + SPARE, &base) || (base < end && base + length + SPARE * PAGE > BOOT_INFO_PA))
        return fail(st, u"no memory");
    uint64_t spare = base + length, moved = base - BOOT_INFO_PA;
    struct boot_info *info = (void *)base;
    clear(info, sizeof *info);
    struct image *image;
    if (!bs->handle_protocol(handle, &loaded, (void **)&image)) {
        command_line(info, image);
        if (!info->command_length)
            command_file(info, image, bs);
    }
    for (size_t i = 0; i < st->tables; i++)
        if (equal(&st->table[i].id, &acpi2) || (!info->rsdp && equal(&st->table[i].id, &acpi1)))
            info->rsdp = (uint64_t)st->table[i].table;
    for (unsigned i = 0; i < elf->phnum; i++)
        if (s[i].type == 1) {
            copy((void *)(s[i].pa + moved), kernel_elf + s[i].offset, s[i].filesz);
        }
    copy((void *)spare, jump_start, jump_end - jump_start);
    uint64_t table = tables(spare + 2 * PAGE);
    size_t size, key, each;
    uint32_t version;
    unsigned tries = 0;
    do { // ending the services may change the map once
        size = sizeof map;
        if (tries++ == 8 || bs->get_map(&size, map, &key, &each, &version))
            return fail(st, u"no memory map");
        if (!vacant(size, each, BOOT_INFO_PA, end))
            return fail(st, u"the place of the kernel is reserved");
    } while (bs->exit(handle, key));
    asm volatile("cli");
    ranges(info, size, each);
    info->magic = BOOT_MAGIC;
#ifdef LOADER_TEST
    extern const char jump_five[], jump_five_end[];
    uint32_t a = 7, b, c = 0, d;
    asm volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    if (c >> 16 & 1) {
        copy((void *)(spare + 1024), jump_five, jump_five_end - jump_five);
        ((void EFI (*)(uint64_t, uint64_t))(spare + 1024))(table + 6 * PAGE, spare + 2 * PAGE);
    }
#endif
    ((EFI jump *)spare)(base, BOOT_INFO_PA, length, elf->entry, table, spare + 2 * PAGE);
    __builtin_unreachable();
}
