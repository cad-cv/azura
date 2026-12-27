// task_exec stages checked arguments and a complete replacement ELF.
// Resolve interpreters before committing descriptors or the old image.
#include <kernel/sysno.h>
#include <kernel/uring.h>
#include <kernel/tty.h>
#include <kernel/signal.h>
#include <kernel/mount.h>

#define MAX_ARG_STRLEN (32 * PAGE_SIZE)
#define ARG_MIN (2UL << 20)

// Charge a pointer and the terminating NUL for every entry. The snapshot
// owns partial pages immediately so space_free handles every error.
static int append(struct snapshot *snap, struct space *src, uintptr_t addr, size_t *budget)
{
    if (*budget <= sizeof addr)
        return -E2BIG;
    *budget -= sizeof addr;
    snap->count++;
    for (size_t i = 0; i < MAX_ARG_STRLEN && *budget;) {
        struct arg_page *p = snap->last;
        if (!p || p->used == sizeof p->data) {
            uintptr_t pa = alloc_pages(1);
            if (!pa)
                return -ENOMEM;
            p = direct(pa);
            p->next = NULL;
            p->used = 0;
            if (snap->last)
                snap->last->next = p;
            else
                snap->first = p;
            snap->last = p;
        }
        char *c = &p->data[p->used];
        size_t left = sizeof p->data - p->used;
        if (left > *budget)
            left = *budget;
        if (left > MAX_ARG_STRLEN - i)
            left = MAX_ARG_STRLEN - i;
        long n = 0;
        if (src)
            n = string_from_user(src, c, addr + i, left);
        else
            while ((size_t)n < left && (c[n] = ((const char *)addr)[i + n], c[n++]))
                ;
        if (n < 0)
            return n;
        p->used += n;
        *budget -= n;
        i += n;
        if (!c[n - 1])
            return 0;
    }
    return -E2BIG;
}

// Linux checks the original argv[0] even when a script replaces it.
static int discarded_name(struct space *src, uintptr_t ptr)
{
    for (size_t i = 0; i < MAX_ARG_STRLEN; i++) {
        char c;
        if (copy_from_user(src, &c, ptr + i, 1))
            return -EFAULT;
        if (!c)
            return 0;
    }
    return -E2BIG;
}

int collect_args(struct image *im, struct task *t, const struct exec_args *args)
{
    struct snapshot *snap = kmalloc(sizeof *snap);
    if (!snap)
        return -ENOMEM;
    *snap = (struct snapshot){.refs = 1};
    im->space.snapshot = snap;
    size_t limit = t ? t->proc->stack_limit / 4 : 0;
    if (limit < ARG_MIN)
        limit = ARG_MIN;
    size_t budget = limit;
    for (unsigned list = 0; list < 2; list++) {
        const char *const *prefix = args->kernel[list];
        for (const char *const *v = prefix; v && *v; v++) {
            int err = append(snap, NULL, (uintptr_t)*v, &budget);
            if (err)
                return err;
        }
        uintptr_t vec = args->user[list];
        for (size_t i = 0; vec; i++) {
            uintptr_t ptr;
            struct space *src = &t->proc->mm->space;
            if (copy_from_user(src, &ptr, vec + i * sizeof ptr, sizeof ptr))
                return -EFAULT;
            if (!ptr)
                break;
            int err = !i && prefix ? discarded_name(src, ptr)
                                   : append(snap, src, ptr, &budget);
            if (err)
                return err;
        }
        size_t bytes = limit - budget - snap->count * sizeof(uintptr_t);
        if (!list) {
            snap->argc = snap->count;
            snap->args = bytes;
        } else {
            snap->env = bytes - snap->args;
        }
    }
    return 0;
}

static bool blank(char c)
{
    return c == ' ' || c == '\t';
}

// Each expansion inserts interpreter, optional single argument and script
// before the original argv[1..]. Keep earlier lines alive for nested scripts.
static int interpreter(struct inode *n, char *line, const char **argv, const char *path)
{
    if (inode_copy(n, 0, line, n->size < 256 ? n->size : 256, false))
        return -EIO;
    unsigned len = 2;
    while (len < n->size && len < 256 && line[len] && line[len] != '\n')
        len++;
    if (len == 256)
        return -ENOEXEC;
    while (len > 2 && blank(line[len - 1]))
        len--;
    line[len] = 0;
    char *name = line + 2;
    while (blank(*name))
        name++;
    if (!*name)
        return -ENOEXEC;
    char *arg = name;
    while (*arg && !blank(*arg))
        arg++;
    if (*arg)
        *arg++ = 0;
    while (blank(*arg))
        arg++;
    int count = 0, extra = *arg ? 2 : 1;
    while (argv[count])
        count++;
    for (int i = count; i > 0; i--)
        argv[i + extra] = argv[i];
    if (!count)
        argv[extra + 1] = NULL;
    argv[0] = name;
    if (*arg)
        argv[1] = arg;
    argv[extra] = path;
    return 0;
}

long task_exec(struct task *t, struct frame *f)
{
    static char path[PATHLEN], lines[4][256];
    bool at = f->x[8] == SYS_execveat; // execveat(fd, path, argv, envp, flags)
    int fd = at ? (int)f->x[0] : CWD, err = user_path(t, f->x[at], path);
    unsigned flags = at ? f->x[4] : 0;
    struct lookup r = {0};
    if (flags & ~0x1100u)
        return -EINVAL;
    if (err)
        return err;
    if (*path || !(flags & 0x1000))
        err = lookup_path(t, fd, path, !(flags & 0x100), &r);
    else { // the open file itself
        struct file *open = getfile(t, fd);
        if (!open)
            return -EBADF;
        r.entry = open->entry;
        r.mnt = open->mnt;
        err = r.entry ? 0 : -EACCES;
    }
    if (err)
        return err;
    if (at && (!*path || (*path != '/' && fd != CWD))) { // as a script will see it
        static char full[PATHLEN];
        char digits[16] = {0}, *p = digits + 15;
        for (unsigned n = fd;; n /= 10) {
            *--p = '0' + n % 10;
            if (n < 10)
                break;
        }
        unsigned n = length(p), rest = *path ? length(path) + 1 : 0;
        if (8 + n + rest >= PATHLEN)
            return -ENAMETOOLONG;
        memcpy(full, "/dev/fd/", 8);
        memcpy(full + 8, p, n);
        full[8 + n] = '/';
        memcpy(full + 9 + n, path, rest ? rest - 1 : 0);
        full[8 + n + rest] = 0;
        memcpy(path, full, 9 + n + rest);
    }
    struct dentry *d = r.entry;

    // Four expansions add at most two words each plus the script and NULL.
    const char *prefix[10] = {0};
    struct exec_args args = {.user = {f->x[1 + at], f->x[2 + at]}};
    const char *current = path;
    for (unsigned depth = 0;; depth++) {
        struct inode *n = d->node;
        if (TYPE(d) != REG || !fs_access(t, n, 1) || (r.mnt && (r.mnt->flags & M_NOEXEC)))
            return -EACCES;
        char magic[2];
        if (n->size < 2 || inode_copy(n, 0, magic, 2, false) || magic[0] != '#' || magic[1] != '!')
            break;
        if (depth == 4)
            return -ELOOP;
        err = interpreter(n, lines[depth], prefix, current);
        if (err)
            return err;
        args.kernel[0] = prefix;
        current = prefix[0];
        err = lookup_path(t, CWD, current, true, &r);
        if (err)
            return err;
        d = r.entry;
    }
    if (t->priv.crowded && limit_crowded(t))
        return -EAGAIN;
    struct exec_creds creds;
    if ((err = cred_exec(t, d->node, r.mnt && (r.mnt->flags & M_NOSUID), &creds)))
        return err;
    args.creds = &creds;
    struct image fresh;
    err = elf_exec(&fresh, t, d->node, d, path, &args);
    if (err)
        return err;
    struct image *next = new_image(fresh);
    if (!next) {
        space_free(&fresh.space);
        return -ENOMEM;
    }
    unsigned tid = t->tid;
    uring_exec(t);
    uring_exit(t);
    t = exec_leader(t);
    retain(d);
    release(t->proc->exe);
    t->proc->exe = d;
    struct mount *from = t->proc->exemnt;
    t->proc->exemnt = mnt_get(r.mnt);
    mnt_put(from);
    const char *base = path;
    for (const char *p = path; *p; p++)
        if (*p == '/')
            base = p + 1;
    memset(t->comm, 0, sizeof t->comm);
    for (unsigned i = 0; i < sizeof t->comm - 1 && base[i]; i++)
        t->comm[i] = base[i];
    files_close(t, true);
    signal_exec(t);
    cred_commit(t, &creds);
    t->robust = 0;
    next->mdwe = mdwe_inherit(t->proc->mm);
    drop_image(t);
    t->proc->mm = next;
    memset(f, 0, sizeof *f);
    frame_enter_user(f, fresh.entry, fresh.sp);
    t->proc->exit_signal = 17;
    trace_exec(t, tid);
    return 0;
}
