// Mounts, superblocks and mount namespaces. A position in the tree is a pair
// of mount and dentry. kernel/mount.c owns the table and walks across mounts,
// mountcall.c has mount(2), umount2 and pivot_root, mountns.c copies trees.
#pragma once
#include <kernel/ref.h>
#include <kernel/vfs.h>
#include <kernel/ns.h>

enum { M_RO = 1, M_NOSUID = 2, M_NODEV = 4, M_NOEXEC = 8, M_NOATIME = 1024 };
#define M_FLAGS (M_RO | M_NOSUID | M_NODEV | M_NOEXEC | M_NOATIME)
struct mount {
    struct superblock *sb;
    struct dentry *root, *covered; // covered belongs to parent
    struct mount *parent, *next, *twin; // twin: scratch while a tree is copied
    struct mntns *ns; // NULL while detached
    unsigned refs, id, flags;
    unsigned locked; // flags a less privileged namespace may not clear
    unsigned group, master; // peer group for propagation, group it only listens to
    const char *type; // name of a filesystem that is a view of another one
    bool pinned, unbindable; // pinned: came along from a more privileged namespace
};
struct mntns {
    struct ns ns;
    struct mount *root;
};
extern struct mntns init_mntns;
extern struct mount *mounts;
#define each_mount(m) for (struct mount *m = mounts; m; m = m->next)

struct superblock *sb_new(enum fs_kind, const char *source);
void sb_free(struct superblock *); // without mounts, the tree may be NULL
struct mount *mount_new(struct superblock *, struct dentry *root, unsigned flags);
void mount_attach(struct mount *, struct mount *parent, struct dentry *covered, struct mntns *);
void mount_unlink(struct mount *); // from its parent and namespace
void mount_reap(void); // retry superblocks that were busy
bool sb_busy(struct superblock *);
struct mount *mount_at(struct mount *, struct dentry *);
bool mount_below(struct mount *, struct mount *top);
bool dentry_below(struct dentry *, struct dentry *top);
void mount_descend(struct mount **, struct dentry **);
static inline void mount_follow(struct mount **m, struct dentry **d)
{
    if ((*d)->mounts)
        mount_descend(m, d);
}
void mnt_free(struct mount *); // the last reference is gone
void mnt_last(struct mount *); // it is about to go
bool mnt_later(struct mount *, int delta); // a sharer counts for itself first, kernel/lot.c
static inline struct mount *mnt_get(struct mount *m)
{
    if (m && !mnt_later(m, 1))
        ref_get(&m->refs);
    return m;
}
static inline void mnt_put(struct mount *m)
{
    if (m && !mnt_later(m, -1) && ref_drop(&m->refs))
        mnt_last(m);
}
void mount_ascend(struct task *, struct mount **, struct dentry **);
struct dentry *mount_pinned(struct dentry *);
struct mount *mount_of(struct task *, struct dentry *);
int path_at(struct task *, struct mount *, struct dentry *, char *out);

struct mount *mount_copy(struct mount *top, struct dentry *root, bool deep, struct mntns *);
void mount_detach(struct mount *top); // with everything below
struct mntns *mntns_copy(struct mntns *, struct userns *);
long mount_call(struct task *, uint64_t *);
long umount_call(struct task *, uint64_t *);
long pivot_call(struct task *, uint64_t *);
