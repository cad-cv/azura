// elf_exec stages a program and optional musl interpreter.
// The Linux entry stack describes the program even when starting ld.so.
#include <kernel/disk.h>
#include <kernel/fast.h>
#include <kernel/ns.h>
#include <kernel/smp.h>
#include <kernel/vdso.h>
#include <arch/abi.h>

struct ehdr {
    unsigned char id[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t size, phentsize, phnum, shentsize, shnum, shstrndx;
} __attribute__((packed));
struct phdr {
    uint32_t type, flags;
    uint64_t offset, va, pa, filesz, memsz, align;
} __attribute__((packed));

#define STACK_TOP (USER_TOP - VDSO_SIZE)
#define STACK_BASE (STACK_TOP - USER_STACK)
#define PIE_BASE 0x10000000UL
#define LD_BASE (1UL << 38)
#define MASK (PAGE_SIZE - 1)
#define STACK_ROOM (USER_STACK < 32 * PAGE_SIZE ? USER_STACK : 32 * PAGE_SIZE)

struct object {
    struct ehdr h;
    struct inode *node;
    const unsigned char *file;
    size_t len;
    uintptr_t base, phdr, entry;
    int error;
    bool lazy; // fault pages in from the file
};

static bool read_at(struct object *o, size_t off, void *dst, size_t len)
{
    if (off > o->len || len > o->len - off)
        return false;
    if (o->node && !cpu_exclusive()) {
        o->error = inode_peek(o->node, off, dst, len) ? 0 : -EAGAIN;
        return !o->error;
    }
    if (o->node) {
        o->error = inode_copy(o->node, off, dst, len, false);
        return !o->error;
    }
    memcpy(dst, o->file + off, len);
    return true;
}

static bool word(struct image *im, uintptr_t *dst, uintptr_t value)
{
    *dst += sizeof value;
    return !copy_to_user(&im->space, *dst - sizeof value, &value, sizeof value);
}

static bool stack(struct image *im, struct object *app, uintptr_t base, const char *path, const struct exec_creds *c,
                  struct task *t)
{
    struct snapshot *snap = im->space.snapshot;
    uint64_t random[2];
    uintptr_t seed = STACK_TOP - 16;
    uintptr_t execfn = seed - length(path) - 1;
    uintptr_t strings = execfn - snap->args - snap->env;
    size_t vectors = (snap->count + 3) * 8 + sizeof snap->aux;
    im->sp = (strings - vectors) & ~15UL;
    im->space.stack = im->sp;
    // Room to begin with, faults below extend it up to RLIMIT_STACK.
    size_t room = t && t->proc->stack_limit < STACK_ROOM ? t->proc->stack_limit : STACK_ROOM;
    uintptr_t bottom = (im->sp & ~MASK) - (room & ~MASK);
    if (!region_vacant(im->space.root, bottom, STACK_TOP) ||
        !region_map(&im->space, &(struct region){.start = bottom, .end = STACK_TOP, .kind = STACK, .prot = 3}) ||
        !vdso_map(im) || !random_bytes(random, sizeof random) ||
        copy_to_user(&im->space, seed, random, sizeof random) ||
        copy_to_user(&im->space, execfn, path, seed - execfn))
        return false;

    uintptr_t dst = im->sp;
    if (!word(im, &dst, snap->argc))
        return false;
    unsigned index = 0;
    bool start = true;
    for (struct arg_page *p = snap->first; p; p = p->next) {
        if (copy_to_user(&im->space, strings, p->data, p->used))
            return false;
        for (size_t i = 0; i < p->used; i++) {
            if (start) {
                if (index++ == snap->argc && !word(im, &dst, 0))
                    return false;
                if (!word(im, &dst, strings + i))
                    return false;
            }
            start = !p->data[i];
        }
        strings += p->used;
    }
    if (index == snap->argc && !word(im, &dst, 0))
        return false;
    if (!word(im, &dst, 0))
        return false;
    // PAGESZ, PHDR, PHENT, PHNUM, ENTRY, RANDOM, SECURE, BASE,
    // HWCAP, EXECFN, UID/EUID/GID/EGID, SYSINFO_EHDR, NULL.
    uint64_t aux[] = {6, PAGE_SIZE, 3, app->phdr, 4, sizeof(struct phdr), 5, app->h.phnum,
                      9, app->entry, 25, seed, 23, c && c->secure, 7, base,
                      16, HWCAP_VALUE, 31, execfn, 11, c ? uid_out(t, c->uid) : 0, 12, c ? uid_out(t, c->euid) : 0,
                      13, c ? gid_out(t, c->gid) : 0, 14, c ? gid_out(t, c->egid) : 0, 33, im->vdso, 0, 0};
    _Static_assert(sizeof aux == sizeof im->space.snapshot->aux, "auxv length");
    if (copy_to_user(&im->space, dst, aux, sizeof aux))
        return false;
    // Preserve the original 128-byte static proc ABI. Dynamic snapshots
    // also expose AT_BASE, baseline FP/ASIMD HWCAP and AT_EXECFN.
    snap->aux_bytes = base ? sizeof aux : 128;
    memcpy(snap->aux, aux, snap->aux_bytes);
    if (!base)
        snap->aux[14] = snap->aux[15] = 0;
    return true;
}

// Read one page of a segment into memory of its own, zeroes around it.
static bool load_page(struct image *im, struct object *o, const struct phdr *p, uintptr_t va)
{
    uintptr_t start = o->base + p->va, stop = start + p->filesz;
    unsigned char *page = user_page(&im->space, va, p->flags & 2, p->flags & 1);
    if (!page) {
        o->error = -ENOMEM;
        return false;
    }
    uintptr_t pos = va < start ? start : va;
    if (pos < stop) {
        size_t count = stop < va + PAGE_SIZE ? stop - pos : va + PAGE_SIZE - pos;
        if (!read_at(o, p->offset + pos - start, page + (pos - va), count))
            return false;
    }
    if (p->flags & 1)
        clean_code(physical(page));
    return true;
}

static bool describe(struct image *im, struct object *o, struct region r)
{
    if (r.start >= r.end || region_map(&im->space, &r))
        return true;
    o->error = -ENOMEM;
    return false;
}

static unsigned protection(const struct phdr *p)
{
    return (p->flags & 4 ? 1 : 0) | (p->flags & 2) | (p->flags & 1 ? 4 : 0);
}

// A program that may still change is copied whole.
static bool now(struct image *im, struct object *o, const struct phdr *p, struct dentry *file)
{
    uintptr_t lo = (o->base + p->va) & ~MASK, hi = (o->base + p->va + p->memsz + MASK) & ~MASK;
    if (!describe(im, o, (struct region){.start = lo, .end = hi, .offset = p->offset & ~MASK, .file = file,
                                         .kind = IMAGE, .prot = protection(p)}))
        return false;
    for (uintptr_t va = lo; va < hi; va += PAGE_SIZE)
        if (!load_page(im, o, p, va))
            return false;
    return true;
}

// Like Linux, map whole pages of the file and anonymous memory behind them.
// Only the page where they meet is read here, to clear its tail.
static bool later(struct image *im, struct object *o, const struct phdr *p, struct dentry *file)
{
    uintptr_t start = o->base + p->va, stop = start + p->filesz;
    uintptr_t lo = start & ~MASK, hi = p->filesz ? (stop + MASK) & ~MASK : lo, end = (start + p->memsz + MASK) & ~MASK;
    unsigned prot = protection(p);
    if (!describe(im, o, (struct region){.start = lo, .end = hi, .offset = p->offset & ~MASK, .file = file,
                                         .kind = TEXT, .prot = prot}) ||
        !describe(im, o, (struct region){.start = hi, .end = end, .kind = MAPPING, .prot = prot}))
        return false;
    return p->memsz == p->filesz || !(stop & MASK) || !p->filesz || load_page(im, o, p, stop & ~MASK);
}

static bool segments(struct image *im, struct object *o, struct dentry *file, bool loader, char *interp)
{
    struct ehdr *h = &o->h;
    size_t len = o->len;
    if (!read_at(o, 0, h, sizeof *h) || h->id[0] != 127 || h->id[1] != 'E' ||
        h->id[2] != 'L' || h->id[3] != 'F' || h->id[4] != 2 ||
        h->id[5] != 1 || h->id[6] != 1 || h->machine != ELF_MACHINE ||
        (h->type != 2 && h->type != 3) || h->version != 1 ||
        h->size != sizeof *h || h->phentsize != sizeof(struct phdr) ||
        h->phnum > 65536 / sizeof(struct phdr) || h->phoff > len ||
        h->phnum > (len - h->phoff) / sizeof(struct phdr))
        return false;
    if (loader && h->type != 3)
        return false;
    uintptr_t base = o->base = loader ? LD_BASE : h->type == 3 ? PIE_BASE : 0;
    if (h->entry >= STACK_BASE - base || h->entry % ELF_ENTRY_ALIGN)
        return false;
    o->entry = base + h->entry;
    struct phdr header, *p = &header;
    size_t phend = h->phoff + h->phnum * sizeof *p;
    // Bound the aggregate by physical memory.
    size_t budget = ram_size;
    bool executable = false;
    for (unsigned i = 0; i < h->phnum; i++) {
        size_t off = h->phoff + i * sizeof *p;
        if (!read_at(o, off, p, sizeof *p))
            return false;
        if (p->type == 3) { // PT_INTERP must be one complete pathname.
            if (!interp || *interp || p->filesz < 2 || p->filesz > PATHLEN ||
                !read_at(o, p->offset, interp, p->filesz) || interp[p->filesz - 1] ||
                length(interp) != p->filesz - 1)
                return false;
        }
        if (p->type != 1)
            continue;
        bool write = p->flags & 2, exec = p->flags & 1;
        uint64_t align = p->align;
        if ((write && exec) || p->filesz > p->memsz ||
            p->offset > len || p->filesz > len - p->offset ||
            p->va >= STACK_BASE - base || p->memsz > STACK_BASE - base - p->va ||
            ((p->va - p->offset) & MASK) ||
            (align && ((align & (align - 1)) ||
                       ((base + p->va - p->offset) & (align - 1)))))
            return false;
        if (!p->memsz)
            continue;
        if (p->memsz > budget) {
            o->error = -ENOMEM;
            return false;
        }
        budget -= p->memsz;
        uintptr_t start = base + p->va, end = start + p->memsz;
        if (!loader && end > im->heap_start)
            im->heap_start = (end + MASK) & ~MASK;
        if (exec && o->entry >= start && o->entry < start + p->filesz)
            executable = true;
        if (p->offset <= h->phoff && phend <= p->offset + p->filesz)
            o->phdr = start + h->phoff - p->offset;
        if ((start & ~MASK) == 0 || !region_vacant(im->space.root, start & ~MASK, (end + MASK) & ~MASK))
            return false;
        if (!(o->lazy ? later : now)(im, o, p, file))
            return false;
    }
    publish_code();
    return executable && o->phdr;
}

// An open writer could change the program under its mapping. Load a private
// copy then. Later writers get ETXTBSY from openat and truncate. For a
// sharer that is a first look, unwritten below decides after the mapping.
static bool stable(struct inode *n)
{
    return !n->writers && !region_text(n, true);
}

#define PLENTY 16384 // free pages from which exec fills in some at once
// Pages that every program needs right away, as far as they are in memory.
// Without this each of them costs an exception.
static void warm(struct image *im, const struct object *app, const struct object *ld)
{
    struct space *s = &im->space;
    if (!pages_plenty(PLENTY))
        return;
    for (const struct object *o = app; o; o = o == app && ld->lazy ? ld : NULL)
        if (o->lazy) {
            space_fault(s, o->entry, 4, NULL);
            space_fault(s, o->phdr, 1, NULL);
        }
    // Initialized data and the start of what follows it.
    for (struct region *r = *regions_of(s->root); r; r = r->next) {
        size_t most = r->kind == TEXT ? 4 * PAGE_SIZE : r->kind == MAPPING ? PAGE_SIZE : 0;
        if (r->root == s->root && r->prot == 3)
            for (uintptr_t va = r->start; va < r->end && va < r->start + most; va += PAGE_SIZE)
                space_fault(s, va, 2, NULL);
    }
}

// A sharer of the kernel lock takes only what is in memory.
static int find_loader(struct task *t, const char *path, struct dentry **d)
{
    struct mount *m;
    struct spot at;
    if (cpu_exclusive())
        return lookup(t, CWD, path, true, d);
    return resolve_fast(t, CWD, path, true, d, &m, &at) || at.slash || !dentry_grab(*d) ? -EAGAIN : 0;
}

// Another sharer may open the file for writing while this one maps it. It looks
// for mappings and counts itself under the lock of the inode, and here the
// mapping came first. So either it sees that one or this sees the writer.
static bool unwritten(struct inode *n)
{
    inode_lock(n);
    bool ok = !n->writers;
    inode_unlock(n);
    return ok;
}

// The program loader. A sharer holds its name until the mappings do.
static int add_loader(struct image *im, struct object *ld, struct dentry *d, bool sharer)
{
    if (TYPE(d) != REG || !(d->node->mode & 0111))
        return -EACCES;
    ld->node = d->node;
    ld->len = ld->node->size;
    ld->lazy = stable(ld->node);
    if (sharer && !ld->lazy)
        return -EAGAIN;
    if (!segments(im, ld, d, true, NULL))
        return ld->error ? ld->error : -ELIBBAD;
    im->entry = ld->entry;
    return 0;
}

static int load(struct image *im, struct object *app, struct dentry *program, struct task *t, const char *path,
                const struct exec_args *args)
{
    // Serialized with the other exec path buffers by the VFS lock.
    static char fixed[PATHLEN];
    char *interp = args->interp ? args->interp : fixed;
    bool sharer = !cpu_exclusive();
    *im = (struct image){0};
    if (sharer)
        space_lock(&t->proc->mm->space);
    int error = collect_args(im, t, args);
    if (sharer) {
        space_unlock(&t->proc->mm->space);
        if (!error && !user_root(&im->space))
            error = -ENOMEM;
    }
    if (error)
        return error;
    if (sharer)
        space_own(&im->space, true);
    interp[0] = 0;
    app->lazy = program && stable(app->node);
    if (sharer && !app->lazy)
        return -EAGAIN;
    if (!segments(im, app, program, false, t ? interp : NULL))
        return app->error ? app->error : -ENOEXEC;
    im->entry = app->entry;
    struct object ld = {0};
    if (*interp) {
        struct dentry *d;
        int err = find_loader(t, interp, &d);
        if (err)
            return err;
        err = add_loader(im, &ld, d, sharer);
        if (sharer)
            release(d);
        if (err)
            return err;
    }
    if (!stack(im, app, ld.base, path, args->creds, t))
        return -ENOMEM;
    im->brk = im->heap_start;
    warm(im, app, &ld);
    if (sharer) {
        space_own(&im->space, false);
        if (!unwritten(app->node) || (ld.node && !unwritten(ld.node)))
            return -EAGAIN;
    }
    return 0;
}

int elf_exec(struct image *im, struct task *t, struct inode *n, struct dentry *d, const char *path,
             const struct exec_args *args)
{
    struct object app = {.node = n, .len = n->size};
    int err = load(im, &app, d, t, path, args);
    if (err)
        space_free(&im->space);
    return err;
}

bool elf_load(struct image *im, const void *file, size_t len,
              const char *const argv[], const char *const envp[])
{
    struct object app = {.file = file, .len = len};
    if (!load(im, &app, NULL, NULL, argv && *argv ? *argv : "",
              &(struct exec_args){.kernel = {argv, envp}}))
        return true;
    space_free(&im->space);
    return false;
}

bool elf_inode(struct image *im, struct inode *n,
               const char *const argv[], const char *const envp[])
{
    return !elf_exec(im, NULL, n, NULL, argv && *argv ? *argv : "",
                     &(struct exec_args){.kernel = {argv, envp}});
}
