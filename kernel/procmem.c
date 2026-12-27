// Memory of a process for proc: memory_usage totals it, memory_proc prints
// maps, smaps, smaps_rollup, statm and oom_score from regions and leaves.
#include <kernel/driver.h>
#include <kernel/vfs.h>

static char path[PATHLEN + 10];

struct usage memory_usage(struct task *t)
{
    struct usage u = {0};
    uintptr_t root = t->proc->mm->space.root;
    for (struct region *r = *regions_of(root); r; r = r->next) {
        if (r->root != root)
            continue;
        size_t pages = (r->end - r->start) / PAGE_SIZE;
        struct resident in = user_resident(root, r->start, r->end);
        u.pages += pages;
        u.rss += in.total;
        u.swap += in.swap;
        *(r->file && !r->file->node->ext ? &u.shmem : &u.file) += in.file;
        if (r->prot & 4)
            u.text += pages;
        if (r->kind == STACK)
            u.stack += pages;
        else if ((r->prot & 2) && !(r->flags & R_SHARED))
            u.data += pages;
        if (r->flags & R_LOCKED)
            u.locked += pages;
    }
    return u;
}

void memory_status(const struct usage *u)
{
    emit("VmSize:\t%l kB\nVmLck:\t%l kB\nVmRSS:\t%l kB\nRssAnon:\t%l kB\nRssFile:\t%l kB\nRssShmem:\t%l kB\n",
         u->pages * 4, u->locked * 4, u->rss * 4, (u->rss - u->file - u->shmem) * 4, u->file * 4, u->shmem * 4);
    emit("VmData:\t%l kB\nVmStk:\t%l kB\nVmExe:\t%l kB\nVmSwap:\t%l kB\n", u->data * 4, u->stack * 4, u->text * 4,
         u->swap * 4);
}

static const char *label(struct task *t, struct region *r, struct dentry *file)
{
    if (r->name && r->kind == MAPPING) {
        const char *parts[] = {file ? "[anon_shmem:" : "[anon:", r->name->text, "]"};
        size_t at = 0;
        for (unsigned i = 0; i < 3; i++) {
            memcpy(path + at, parts[i], length(parts[i]) + 1);
            at += length(parts[i]);
        }
        return path;
    }
    if (!file)
        return r->kind == HEAP ? "[heap]" : r->kind == STACK ? "[stack]" : r->kind == VDSO ? "[vdso]" : "";
    if (file->node->sb && file->node->sb->kind == SHMFS)
        return shared_name(file->node);
    if (path_of(t, file, path) >= 0)
        return path;
    // An unlinked file keeps its directory.
    if (!file->removed || !file->parent || path_of(t, file->parent, path) < 0)
        return "";
    size_t n = length(path), more = length(file->name);
    if (n + more + 2 > PATHLEN)
        return "";
    if (path[n - 1] != '/')
        path[n++] = '/';
    memcpy(path + n, file->name, more);
    memcpy(path + n + more, " (deleted)", 11);
    return path;
}

static void heading(struct task *t, struct region *r)
{
    struct dentry *file = r->kind == IMAGE && !r->file ? t->proc->exe : r->file;
    struct superblock *sb = file ? file->node->sb : NULL;
    emit("%08x-%08x %s%s%s%s %08x %02x:%02x %u %s\n", r->start, r->end, r->prot & 1 ? "r" : "-",
         r->prot & 2 ? "w" : "-", r->prot & 4 ? "x" : "-", (r->flags & R_SHARED) && r->kind != VDSO ? "s" : "p",
         file ? r->offset : 0UL, sb ? (uint64_t)DEVICE_MAJOR(sb->dev) : 0UL, sb ? (uint64_t)DEVICE_MINOR(sb->dev) : 0UL,
         file ? file->node->ino : 0u, label(t, r, file));
}

static void details(const struct resident *in, size_t locked)
{
    emit("Rss: %l kB\nPss: %l kB\nShared_Clean: %l kB\nShared_Dirty: %l kB\nPrivate_Clean: %l kB\n",
         in->total * 4, in->pss / 1024, in->kinds[1][0] * 4, in->kinds[1][1] * 4, in->kinds[0][0] * 4);
    emit("Private_Dirty: %l kB\nReferenced: %l kB\nAnonymous: %l kB\nAnonHugePages: %l kB\nSwap: %l kB\nSwapPss: %l "
         "kB\nLocked: %l kB\n",
         in->kinds[0][1] * 4, in->total * 4, (in->total - in->file) * 4, in->huge * 4, in->swap * 4, in->swap * 4,
         locked);
}

static void add(struct resident *sum, const struct resident *in)
{
    sum->total += in->total;
    sum->file += in->file;
    sum->pss += in->pss;
    sum->swap += in->swap;
    sum->huge += in->huge;
    for (int i = 0; i < 4; i++)
        sum->kinds[i / 2][i % 2] += in->kinds[i / 2][i % 2];
}

static void flags(struct region *r)
{
    emit("VmFlags:%s%s%s%s mr mw me%s%s%s%s%s%s%s%s%s\n", r->prot & 1 ? " rd" : "", r->prot & 2 ? " wr" : "",
         r->prot & 4 ? " ex" : "", r->flags & R_SHARED ? " sh" : "", r->kind == STACK ? " gd" : "",
         r->flags & R_LOCKED ? " lo" : "", r->flags & R_NOFORK ? " dc" : "", r->flags & R_NORESERVE ? " nr" : "",
         r->flags & R_WIPE ? " wf" : "", r->flags & R_NODUMP ? " dd" : "", r->flags & R_HUGE ? " hg" : "",
         r->flags & R_NOHUGE ? " nh" : "", r->flags & R_MERGE ? " mg" : "");
}

// False if the name is not about memory.
bool memory_proc(struct task *t, const char *name)
{
    bool maps = same(name, "maps"), smaps = same(name, "smaps"), rollup = same(name, "smaps_rollup");
    if (same(name, "statm")) {
        struct usage u = memory_usage(t);
        emit("%l %l %l %l 0 %l 0\n", u.pages, u.rss, u.file + u.shmem, u.text, u.data + u.stack);
        return true;
    }
    if (same(name, "oom_score")) {
        emit("%l\n", memory_usage(t).rss * 1000 / (ram_size / PAGE_SIZE));
        return true;
    }
    if (!maps && !smaps && !rollup)
        return false;
    struct resident sum = {0};
    size_t locked = 0;
    uintptr_t root = t->proc->mm->space.root, first = 0, last = 0;
    for (struct region *r = *regions_of(root); r; r = r->next) {
        if (r->root != root)
            continue;
        if (!rollup)
            heading(t, r);
        if (maps)
            continue;
        struct resident in = user_resident(root, r->start, r->end);
        size_t held = r->flags & R_LOCKED ? in.pss / 1024 : 0;
        if (smaps) {
            emit("Size: %l kB\nKernelPageSize: 4 kB\nMMUPageSize: 4 kB\n", (r->end - r->start) / 1024);
            details(&in, held);
            flags(r);
        }
        add(&sum, &in);
        locked += held;
        first = first ? first : r->start;
        last = r->end;
    }
    if (rollup && last) {
        emit("%08x-%08x ---p 00000000 00:00 0 [rollup]\n", first, last);
        details(&sum, locked);
    }
    return true;
}
