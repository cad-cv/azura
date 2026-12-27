// Extended attributes above the filesystems: names, permissions, ACLs and file
// capabilities. ext4 stores through ext_attr_*, tmpfs and devfs keep a list in
// memory.
#include <kernel/disk.h>
#include <kernel/xattr.h>

enum { SET, GET, LIST, REMOVE };
#define MEMORY_MAX 16384 // bytes for each inode in memory

struct memattr {
    struct memattr *next;
    unsigned space, size;
    unsigned char *value; // behind the name
    char name[];
};

static const struct {
    unsigned space;
    const char *text;
} prefixes[] = {{XA_USER, "user."}, {XA_TRUSTED, "trusted."}, {XA_SECURITY, "security."},
                {XA_ACL, "system.posix_acl_access"}, {XA_DEFAULT, "system.posix_acl_default"}};
#define PREFIXES (sizeof prefixes / sizeof *prefixes)

struct extra *extra_of(struct inode *n)
{
    if (!n->extra && (n->extra = kmalloc(sizeof *n->extra)))
        *n->extra = (struct extra){0};
    return n->extra;
}

void extra_free(struct inode *n)
{
    struct extra *x = n->extra;
    if (!x)
        return;
    while (x->list) {
        struct memattr *next = x->list->next;
        kfree(x->list);
        x->list = next;
    }
    kfree(x->acl[0]);
    kfree(x->acl[1]);
    kfree(x);
    n->extra = NULL;
}

int extra_load(struct inode *n, unsigned space, const unsigned char *p, size_t size)
{
    struct extra *x = extra_of(n);
    if (!x)
        return -ENOMEM;
    if (space == XA_SECURITY) {
        x->cap_size = p && size <= sizeof x->cap ? size : 0;
        memcpy(x->cap, p, x->cap_size);
        return 0;
    }
    struct acl *a;
    int err = acl_import(&a, p, size, true);
    if (err == -ENOMEM)
        return err;
    // Damaged. Admit only the owner instead of trusting the mode.
    if (err && !(a = kmalloc(sizeof *a)))
        return -ENOMEM;
    if (err)
        a->count = 0;
    kfree(x->acl[space - XA_ACL]);
    x->acl[space - XA_ACL] = a;
    return 0;
}

static struct memattr **memory_find(struct inode *n, unsigned space, const char *name)
{
    struct memattr **p = &n->extra->list;
    while (*p && ((*p)->space != space || !same((*p)->name, name)))
        p = &(*p)->next;
    return p;
}

static int memory_set(struct inode *n, unsigned space, const char *name, const unsigned char *value,
                      size_t size, unsigned flags)
{
    struct extra *x = value ? extra_of(n) : n->extra;
    if (!x)
        return value ? -ENOMEM : -ENODATA;
    struct memattr **at = memory_find(n, space, name), *old = *at, *a = NULL;
    size_t len = length(name) + 1, before = old ? length(old->name) + 1 + old->size : 0;
    if (old && (flags & 1))
        return -EEXIST;
    if (!old && (!value || (flags & 2)))
        return -ENODATA;
    if (value) {
        if (x->used - before + len + size > MEMORY_MAX)
            return -ENOSPC;
        if (!(a = kmalloc(sizeof *a + len + size)))
            return -ENOMEM;
        *a = (struct memattr){.space = space, .size = size, .value = (unsigned char *)a->name + len};
        memcpy(a->name, name, len);
        memcpy(a->value, value, size);
        a->next = old ? old->next : NULL;
        x->used += len + size;
    }
    *at = a ? a : old->next;
    x->used -= before;
    kfree(old);
    stamp(n, CHANGE);
    return 0;
}

static bool is_caps(unsigned space, const char *name)
{
    return space == XA_SECURITY && same(name, "capability");
}

static int store(struct inode *n, unsigned space, const char *name, const unsigned char *value,
                 size_t size, unsigned flags)
{
    if (value && is_caps(space, name) && !extra_of(n))
        return -ENOMEM;
    int err = n->ext ? ext_attr_set(n, space, name, value, size, flags)
                     : memory_set(n, space, name, value, size, flags);
    if (!err && is_caps(space, name) && n->extra)
        extra_load(n, space, value, size);
    return err;
}

int caps_clear(struct inode *n)
{
    if (!n->extra || !n->extra->cap_size)
        return 0;
    int err = store(n, XA_SECURITY, "capability", NULL, 0, 0);
    return err == -ENODATA ? 0 : err;
}

// Version 2, or 3 with the user that is root in its namespace.
static bool valid_caps(const unsigned char *p, size_t size)
{
    unsigned magic = 0;
    if (size >= 4)
        memcpy(&magic, p, 4);
    magic &= 0xff000000;
    return (magic == 0x02000000 && size == 20) || (magic == 0x03000000 && size == 24);
}

static int allowed(struct task *t, struct inode *n, unsigned space, const char *name, bool write)
{
    unsigned type = n->mode & 0170000;
    if (space == XA_TRUSTED)
        return capable(t, CAP_SYS_ADMIN) ? 0 : write ? -EPERM : -ENODATA;
    if (space == XA_SECURITY)
        return !write || capable(t, same(name, "capability") ? CAP_SETFCAP : CAP_SYS_ADMIN) ? 0 : -EPERM;
    if (type != REG && type != DIR)
        return write ? -EPERM : -ENODATA;
    if (write && type == DIR && (n->mode & 01000) && !fs_owned(t, n))
        return -EPERM;
    return fs_access(t, n, write ? 2 : 4) ? 0 : -EACCES;
}

static long give(struct task *t, uintptr_t to, size_t room, const void *from, size_t size)
{
    if (!room)
        return size;
    if (room < size)
        return -ERANGE;
    return copy_to_user(&t->proc->mm->space, to, from, size) ? -EFAULT : (long)size;
}

struct names {
    struct task *t;
    size_t used;
    char text[2 * PAGE_SIZE];
};

static int add_name(void *to, unsigned space, const unsigned char *name, unsigned len)
{
    struct names *all = to;
    unsigned i = 0;
    while (i < PREFIXES && prefixes[i].space != space)
        i++;
    if (i == PREFIXES || (space == XA_TRUSTED && !capable(all->t, CAP_SYS_ADMIN)))
        return 0;
    size_t first = length(prefixes[i].text);
    if (all->used + first + len + 1 > sizeof all->text)
        return -E2BIG;
    memcpy(all->text + all->used, prefixes[i].text, first);
    memcpy(all->text + all->used + first, name, len);
    all->used += first + len;
    all->text[all->used++] = 0;
    return 0;
}

static long list(struct task *t, struct inode *n, uintptr_t to, size_t room)
{
    static struct names all;
    all.t = t;
    all.used = 0;
    int err = 0;
    if (n->ext)
        err = ext_attr_each(n, add_name, &all);
    else if (n->extra) {
        for (unsigned i = 0; i < 2; i++)
            if (n->extra->acl[i])
                add_name(&all, XA_ACL + i, NULL, 0);
        for (struct memattr *a = n->extra->list; a && !err; a = a->next)
            err = add_name(&all, a->space, (unsigned char *)a->name, length(a->name));
    }
    return err ? err : give(t, to, room, all.text, all.used);
}

static long get(struct task *t, struct inode *n, unsigned space, const char *name, uint64_t *a)
{
    static unsigned char value[PAGE_SIZE];
    if (space == XA_ACL || space == XA_DEFAULT) {
        if ((n->mode & 0170000) == LINK)
            return -EOPNOTSUPP;
        struct acl *acl = n->extra ? n->extra->acl[space - XA_ACL] : NULL;
        if (acl && !acl->count)
            return -EIO;
        return acl ? give(t, a[2], a[3], value, acl_export(acl, value, false)) : -ENODATA;
    }
    if (n->ext) {
        int size = ext_attr_get(n, space, name, value, sizeof value);
        return size < 0 ? size : give(t, a[2], a[3], value, size);
    }
    struct memattr *found = n->extra ? *memory_find(n, space, name) : NULL;
    return found ? give(t, a[2], a[3], found->value, found->size) : -ENODATA;
}

// The arguments after the file: name, value, size and flags, or for a list
// buffer and size.
long xattr_call(struct task *t, struct dentry *d, unsigned kind, uint64_t *a)
{
    static char full[256];
    static unsigned char value[PAGE_SIZE];
    struct inode *n = d->node;
    if (!n->ext && n->sb->kind != TMPFS && n->sb->kind != DEVFS)
        return kind == GET ? -ENODATA : kind == LIST ? 0 : -EOPNOTSUPP;
    if (kind == LIST)
        return list(t, n, a[1], a[2]);
    long len = string_from_user(&t->proc->mm->space, full, a[1], sizeof full);
    if (len < 0)
        return len;
    if (len == sizeof full || !len)
        return -ERANGE;
    unsigned space = 0;
    const char *name = full;
    for (unsigned i = 0; i < PREFIXES && !space; i++) {
        size_t skip = length(prefixes[i].text);
        bool acl = prefixes[i].space == XA_ACL || prefixes[i].space == XA_DEFAULT;
        if (length(full) >= skip && !memcmp(full, prefixes[i].text, skip) && (!acl || !full[skip])) {
            space = prefixes[i].space;
            name = full + skip;
        }
    }
    bool acl = space == XA_ACL || space == XA_DEFAULT;
    if (!space)
        return -EOPNOTSUPP;
    if (!*name && !acl)
        return -EINVAL;
    int err = acl ? 0 : allowed(t, n, space, name, kind != GET);
    if (err)
        return err;
    if (kind == GET)
        return get(t, n, space, name, a);
    if (n->ext && !ext_writable)
        return -EROFS;
    size_t size = kind == SET ? a[3] : 0;
    if (kind == SET) {
        if (a[4] & ~3UL)
            return -EINVAL;
        if (size > 65536)
            return -E2BIG;
        if (size > sizeof value)
            return -ENOSPC;
        if (copy_from_user(&t->proc->mm->space, value, a[2], size))
            return -EFAULT;
    }
    if (acl) {
        struct acl *list = NULL;
        if (size && (err = acl_import(&list, value, size, false)))
            return err;
        return acl_set(t, n, space - XA_ACL, list);
    }
    if (kind == SET && is_caps(space, name) && !valid_caps(value, size))
        return -EINVAL;
    return store(n, space, name, kind == SET ? value : NULL, size, kind == SET ? a[4] : 0);
}
