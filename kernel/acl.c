// POSIX access control lists: formats, permission check, inheritance, chmod.
#include <kernel/disk.h>
#include <kernel/xattr.h>

#define NOBODY UINT32_MAX

static unsigned get16(const unsigned char *p) { return p[0] | p[1] << 8; }

static void set16(unsigned char *p, unsigned v)
{
    p[0] = v;
    p[1] = v >> 8;
}

static bool named(unsigned tag) { return tag == ACL_USER || tag == ACL_GROUP; }

// The owner, users, the group, groups, the mask if there are names, others.
static bool valid(const struct acl *a)
{
    unsigned last = 0;
    bool names = false, mask = false, base[3] = {false};
    for (unsigned i = 0; i < a->count; i++) {
        const struct ace *e = &a->e[i];
        unsigned tag = e->tag;
        if (e->perm > 7 || !tag || tag > ACL_OTHER || tag & (tag - 1) || tag < last || (tag == last && !named(tag)))
            return false;
        if (named(tag) && e->id == NOBODY)
            return false;
        last = tag;
        names |= named(tag);
        mask |= tag == ACL_MASK;
        base[0] |= tag == ACL_USER_OBJ;
        base[1] |= tag == ACL_GROUP_OBJ;
        base[2] |= tag == ACL_OTHER;
    }
    return base[0] && base[1] && base[2] && (mask || !names);
}

// The system calls use version 2 with eight bytes for each entry. ext4 has
// version 1 and leaves out the ID where the tag needs none.
int acl_import(struct acl **out, const unsigned char *p, size_t size, bool disk)
{
    unsigned version, count = 0;
    *out = NULL;
    if (size < 4)
        return -EINVAL;
    memcpy(&version, p, 4);
    if (version != (disk ? 1 : 2))
        return disk ? -EINVAL : -EOPNOTSUPP;
    if (!disk && size % 8 != 4)
        return -EINVAL;
    for (size_t at = 4; at < size; at += disk && !named(get16(p + at)) ? 4 : 8, count++)
        if (size - at < 4 || (named(get16(p + at)) && size - at < 8))
            return -EINVAL;
    if (!count)
        return disk ? -EINVAL : 0; // an empty list removes the ACL
    if (count > ACL_MAX)
        return -E2BIG;
    struct acl *a = kmalloc(sizeof *a + count * sizeof a->e[0]);
    if (!a)
        return -ENOMEM;
    a->count = count;
    p += 4;
    for (unsigned i = 0; i < count; i++) {
        a->e[i] = (struct ace){get16(p), get16(p + 2), NOBODY};
        if (named(a->e[i].tag))
            memcpy(&a->e[i].id, p + 4, 4);
        p += disk && !named(a->e[i].tag) ? 4 : 8;
    }
    if (!valid(a)) {
        kfree(a);
        return -EINVAL;
    }
    *out = a;
    return 0;
}

size_t acl_export(const struct acl *a, unsigned char *p, bool disk)
{
    unsigned version = disk ? 1 : 2;
    unsigned char *start = p;
    memcpy(p, &version, 4);
    p += 4;
    for (unsigned i = 0; i < a->count; i++) {
        set16(p, a->e[i].tag);
        set16(p + 2, a->e[i].perm);
        if (!disk || named(a->e[i].tag))
            memcpy(p + 4, &a->e[i].id, 4);
        p += disk && !named(a->e[i].tag) ? 4 : 8;
    }
    return p - start;
}

static bool in_group(struct task *t, unsigned gid)
{
    struct inode n = {.gid = gid};
    return fs_group(t, &n);
}

int acl_check(struct task *t, struct inode *n, unsigned want)
{
    const struct acl *a = n->extra->acl[0];
    unsigned mask = 7, others = 0;
    bool member = false;
    for (unsigned i = 0; i < a->count; i++) {
        if (a->e[i].tag == ACL_MASK)
            mask = a->e[i].perm;
        if (a->e[i].tag == ACL_OTHER)
            others = a->e[i].perm;
    }
    for (unsigned i = 0; i < a->count; i++) {
        const struct ace *e = &a->e[i];
        if (e->tag == ACL_USER && e->id == t->fsuid)
            return (e->perm & mask & want) == want;
        if ((e->tag == ACL_GROUP_OBJ && fs_group(t, n)) || (e->tag == ACL_GROUP && in_group(t, e->id))) {
            // Any group that grants all of it will do.
            if ((e->perm & want) == want)
                return (mask & want) == want;
            member = true;
        }
    }
    return a->count && !member && (others & want) == want;
}

static struct acl *copy(const struct acl *a)
{
    size_t size = sizeof *a + a->count * sizeof a->e[0];
    struct acl *b = kmalloc(size);
    if (b)
        memcpy(b, a, size);
    return b;
}

// The entry that the group bits of the mode show.
static struct ace *group_entry(struct acl *a)
{
    struct ace *found = NULL;
    for (unsigned i = 0; i < a->count; i++)
        if (a->e[i].tag == ACL_MASK || (a->e[i].tag == ACL_GROUP_OBJ && !found))
            found = &a->e[i];
    return found;
}

static struct ace *entry(struct acl *a, unsigned tag)
{
    for (unsigned i = 0; i < a->count; i++)
        if (a->e[i].tag == tag)
            return &a->e[i];
    return NULL;
}

static unsigned mode_of(struct acl *a)
{
    return entry(a, ACL_USER_OBJ)->perm << 6 | group_entry(a)->perm << 3 | entry(a, ACL_OTHER)->perm;
}

// Three entries say no more than the mode does.
static bool plain(const struct acl *a) { return a->count == 3; }

// Store the ACL together with the mode, on ext4 in one transaction.
static int put(struct inode *n, unsigned which, struct acl *a, unsigned mode)
{
    static unsigned char bytes[PAGE_SIZE];
    unsigned old = n->mode;
    struct extra *x = a ? extra_of(n) : n->extra;
    int err = a && !x ? -ENOMEM : 0;
    n->mode = mode;
    if (!err && n->ext) {
        size_t size = a ? acl_export(a, bytes, true) : 0;
        err = ext_attr_set(n, XA_ACL + which, "", a ? bytes : NULL, size, 0);
        if (err == -ENODATA)
            err = ext_save(n);
    }
    if (err) {
        n->mode = old;
        kfree(a);
        return err;
    }
    if (x) {
        kfree(x->acl[which]);
        x->acl[which] = a;
    }
    stamp(n, CHANGE);
    return 0;
}

int acl_set(struct task *t, struct inode *n, unsigned which, struct acl *a)
{
    unsigned type = n->mode & 0170000, mode = n->mode;
    int err = type == LINK ? -EOPNOTSUPP : which && type != DIR ? (a ? -EACCES : 1) : !fs_owned(t, n) ? -EPERM : 0;
    if (err) {
        kfree(a);
        return err < 0 ? err : 0;
    }
    if (!which && a) {
        mode = (mode & ~0777u) | mode_of(a);
        if (!fs_group(t, n) && !capable(t, CAP_FSETID))
            mode &= ~02000u;
        if (plain(a)) {
            kfree(a);
            a = NULL;
        }
    }
    stamp(n, CHANGE);
    return put(n, which, a, mode);
}

int acl_chmod(struct inode *n, unsigned mode)
{
    if (!n->extra->acl[0]->count)
        return -EIO;
    struct acl *a = copy(n->extra->acl[0]);
    if (!a)
        return -ENOMEM;
    entry(a, ACL_USER_OBJ)->perm = mode >> 6 & 7;
    group_entry(a)->perm = mode >> 3 & 7;
    entry(a, ACL_OTHER)->perm = mode & 7;
    return put(n, 0, a, mode);
}

// A new inode, not on disk yet. Its mode has not seen the umask, because the
// default ACL of the directory takes that role.
int acl_inherit(struct inode *dir, struct inode *n)
{
    const struct acl *from = dir->extra ? dir->extra->acl[1] : NULL;
    unsigned type = n->mode & 0170000;
    if (!from || type == LINK)
        return 0;
    if (!from->count)
        return -EIO;
    struct extra *x = extra_of(n);
    struct acl *a = x ? copy(from) : NULL, *both = a && type == DIR ? copy(from) : NULL;
    if (!a || (type == DIR && !both)) {
        kfree(a);
        return -ENOMEM;
    }
    entry(a, ACL_USER_OBJ)->perm &= n->mode >> 6;
    group_entry(a)->perm &= n->mode >> 3;
    entry(a, ACL_OTHER)->perm &= n->mode;
    n->mode = (n->mode & ~0777u) | mode_of(a);
    if (plain(a)) {
        kfree(a);
        a = NULL;
    }
    x->acl[0] = a;
    x->acl[1] = both;
    return 0;
}
