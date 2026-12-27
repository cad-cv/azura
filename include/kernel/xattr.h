// Extended attributes, POSIX ACLs and file capabilities of an inode.
// struct extra is absent for almost every inode, so tests for it stay cheap.
#pragma once
#include <kernel/vfs.h>

struct task;
// ACL entries in the order of the tags. An ACL without entries stands for one
// that could not be read, it admits nobody.
enum acl_tag { ACL_USER_OBJ = 1, ACL_USER = 2, ACL_GROUP_OBJ = 4, ACL_GROUP = 8, ACL_MASK = 16, ACL_OTHER = 32 };
struct acl {
    unsigned count;
    struct ace { uint16_t tag, perm; unsigned id; } e[];
};
#define ACL_MAX 500 // entries that fit one page on every filesystem

struct memattr; // attributes kept in memory, see kernel/xattr.c
struct extra {
    struct acl *acl[2]; // for access, and the default of a directory
    unsigned char cap[24]; // security.capability as stored
    unsigned cap_size;
    struct memattr *list;
    size_t used; // bytes in list
};

// Name spaces as ext4 numbers them.
enum { XA_USER = 1, XA_ACL = 2, XA_DEFAULT = 3, XA_TRUSTED = 4, XA_SECURITY = 6 };
long xattr_call(struct task *, struct dentry *, unsigned kind, uint64_t *); // set, get, list, remove
struct extra *extra_of(struct inode *); // allocates it, NULL without memory
void extra_free(struct inode *);
// Take cap or ACL bytes as found on disk into the inode.
int extra_load(struct inode *, unsigned space, const unsigned char *, size_t);
int caps_clear(struct inode *); // the contents or the owner change

int acl_import(struct acl **, const unsigned char *, size_t, bool disk); // -EINVAL, -EOPNOTSUPP or -ENOMEM
size_t acl_export(const struct acl *, unsigned char *, bool disk);       // at most a page
int acl_check(struct task *, struct inode *, unsigned mask);             // 1 grants, 0 denies
int acl_inherit(struct inode *dir, struct inode *);
int acl_chmod(struct inode *, unsigned mode);
int acl_set(struct task *, struct inode *, unsigned which, struct acl *); // takes the ACL

// Storage on ext4. Without a value the attribute goes away.
int ext_attr_get(struct inode *, unsigned space, const char *, unsigned char *, size_t); // size or -ENODATA
int ext_attr_set(struct inode *, unsigned space, const char *, const unsigned char *, size_t, unsigned flags);
// Call name for each attribute until it fails.
int ext_attr_each(struct inode *, int (*name)(void *, unsigned space, const unsigned char *, unsigned len), void *);
