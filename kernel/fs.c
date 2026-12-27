// Root, working directory and umask of a process, which clone with CLONE_FS
// lets several processes share.
#include <kernel/mount.h>
#include <kernel/ref.h>

struct fs no_fs = {.refs = 1};

// Without from it is that of the first process.
struct fs *fs_copy(const struct fs *from)
{
    struct fs *fs = kmalloc(sizeof *fs);
    if (!fs)
        return NULL;
    *fs = from ? (struct fs){1,
                             __atomic_load_n(&from->umask, __ATOMIC_RELAXED),
                             from->root,
                             from->cwd,
                             from->rootmnt,
                             from->cwdmnt}
               : (struct fs){1, 022, vfs_root, vfs_root, init_mntns.root, init_mntns.root};
    retain(fs->root);
    retain(fs->cwd);
    mnt_get(fs->rootmnt);
    mnt_get(fs->cwdmnt);
    return fs;
}

// Sharers come here too, when processes with the same one end at once.
void fs_put(struct fs *fs)
{
    if (!fs || fs == &no_fs || !ref_drop(&fs->refs))
        return;
    release(fs->cwd);
    release(fs->root);
    mnt_put(fs->cwdmnt);
    mnt_put(fs->rootmnt);
    kfree(fs);
}

void fs_share(struct process *p, struct process *with)
{
    ref_get(&with->fs->refs);
    fs_put(p->fs);
    p->fs = with->fs;
}

void fs_exit(struct process *p)
{
    struct fs *fs = p->fs;
    p->fs = &no_fs;
    fs_put(fs);
}
