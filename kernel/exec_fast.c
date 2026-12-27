// execve of a program that is in memory, under a share of the kernel lock.
// exec_shared stages the new image like task_exec with the same code of
// kernel/elf.c and commits it. Scripts, privileges, other threads and all that
// has to wait are left to kernel/exec.c.
#include <kernel/cgroup.h>
#include <kernel/disk.h>
#include <kernel/fast.h>
#include <kernel/mount.h>
#include <kernel/ref.h>
#include <kernel/tasks.h>
#include <kernel/uring.h>
#include <kernel/xattr.h>

struct buffers { char path[PATHLEN], interp[PATHLEN]; };
#define BUFFER_PAGES (sizeof(struct buffers) / PAGE_SIZE)

// Descriptors that end with exec have other owners, so that closing them here
// has no consequence. Closing the last one can do anything.
static bool files_fit(struct process *p)
{
    uint64_t any = 0;
    for (unsigned i = 0; i < p->capacity; i += 64)
        any |= p->cloexec[i / 64];
    if (!any)
        return true;
    if (p->capacity != INLINE_FDS || locks_owned(p->pid))
        return false;
    for (unsigned i = 0; i < p->capacity; i++) {
        struct file *f = p->cloexec[i / 64] >> i % 64 & 1 ? p->files[i] : NULL;
        if (f && (f->socket || f->edges || f->uring || (f->entry && (f->entry->node->device || f->entry->node->ext)) ||
                  __atomic_load_n(&f->refs, __ATOMIC_RELAXED) == 1))
            return false;
    }
    return true;
}

static void file_late(void *f) { file_put(f); }

// Another owner may have gone meanwhile. True if one waits to be closed.
static bool files_leave(struct process *p)
{
    bool late = false;
    for (unsigned i = 0; i < p->capacity; i += 64)
        for (uint64_t bits = p->cloexec[i / 64]; bits; bits &= bits - 1) {
            struct file **at = &p->files[i + __builtin_ctzl(bits)], *f = *at;
            *at = NULL;
            if (f && ref_drop(&f->refs)) {
                share_later(file_late, f);
                late = true;
            }
        }
    memset(p->cloexec, 0, sizeof p->cloexec);
    return late;
}

// An ELF file in memory that gives the caller nothing it does not have yet.
static bool program(struct task *t, const char *path, struct dentry **d, struct mount **m, struct exec_creds *creds)
{
    char magic[2];
    struct spot at;
    if (!*path || resolve_fast(t, CWD, path, true, d, m, &at) || at.slash)
        return false;
    struct inode *n = (*d)->node;
    return TYPE(*d) == REG && fs_access(t, n, 1) && !(*m && ((*m)->flags & M_NOEXEC)) && !(n->mode & 06000) &&
           !(n->extra && n->extra->cap_size) && n->size > 2 && inode_peek(n, 0, magic, 2) && magic[0] == 127 &&
           !cred_exec(t, n, *m && ((*m)->flags & M_NOSUID), creds);
}

static struct image *stage(struct task *t, struct frame *f, struct buffers *b, struct dentry **d, struct mount **m,
                           struct exec_creds *creds)
{
    struct space *s = &t->proc->mm->space;
    struct exec_args args = {.user = {f->x[1], f->x[2]}, .creds = creds, .interp = b->interp};
    struct image fresh, *next;
    space_lock(s);
    bool ok = user_fast_string(s, b->path, f->x[0], sizeof b->path);
    space_unlock(s);
    if (!ok || !program(t, b->path, d, m, creds) || !dentry_grab(*d))
        return NULL;
    if (elf_exec(&fresh, t, (*d)->node, *d, b->path, &args)) {
        release(*d);
        return NULL;
    }
    if (!(next = new_image(fresh))) {
        space_free(&fresh.space);
        release(*d);
    }
    return next;
}

static void rename_task(struct task *t, const char *path)
{
    const char *base = path;
    for (const char *p = path; *p; p++)
        if (*p == '/')
            base = p + 1;
    memset(t->comm, 0, sizeof t->comm);
    for (unsigned i = 0; i < sizeof t->comm - 1 && base[i]; i++)
        t->comm[i] = base[i];
}

enum share exec_shared(struct task *t, struct frame *f)
{
    struct process *p = t->proc;
    if (p->refs != 1 || t != p->head || p->timers || uring_rings || t->priv.crowded || disk_owner ||
        !p->mm->space.root || !space_plain() || cgroup_bounded || tasks_traced || !files_fit(p))
        return SHARE_LEAVE;
    uintptr_t pages = alloc_pages(BUFFER_PAGES);
    if (!pages)
        return SHARE_LEAVE;
    struct buffers *b = direct(pages);
    struct dentry *d = NULL;
    struct mount *m = NULL;
    struct exec_creds creds;
    struct image *next = stage(t, f, b, &d, &m, &creds);
    if (!next) { // whatever is wrong, the ordinary path finds out
        t->cold = 0;
        free_pages(pages, BUFFER_PAGES);
        return SHARE_LEAVE;
    }

    struct cpu *c = this_cpu();
    release(p->exe);
    p->exe = d; // grabbed in stage
    struct mount *from = p->exemnt;
    p->exemnt = mnt_get(m);
    mnt_put(from);
    rename_task(t, b->path);
    free_pages(pages, BUFFER_PAGES);
    bool late = files_leave(p);
    signal_exec(t);
    cred_commit(t, &creds);
    t->robust = 0;
    next->mdwe = mdwe_inherit(p->mm);
    leave_image(t);
    p->mm = next;
    memset(f, 0, sizeof *f);
    frame_enter_user(f, next->entry, next->sp);
    trace_exec(t, t->tid);
    t->saved = f;

    tasks_enter();
    struct task *lender = p->lender;
    p->exit_signal = 17;
    if (lender) {
        lender->trace.released = p->pid;
        lender->vfork_wait = false;
        p->lender = NULL;
        rouse(c, lender, false);
    }
    if (!late) {
        tasks_leave();
        return SHARE_RELOAD;
    }
    // The file must not stay open for long, so the lock holder goes first.
    share_charge(c, t);
    t->cpu = NULL;
    rouse(c, t, false);
    tasks_leave();
    return share_switch(NULL, true);
}
