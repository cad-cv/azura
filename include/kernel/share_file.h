// Shared between the file calls that run under a share of the kernel lock:
// kernel/share_file.c, share_name.c and share_write.c.
#pragma once
#include <kernel/fast.h>
#include <kernel/share.h>

bool share_files(struct task *); // nothing in the way
bool share_plain(struct inode *);
bool share_path(struct task *, uintptr_t from, char *path, size_t len);
int share_slot(struct task *); // a free descriptor, or -1
void share_install(struct task *, int fd, struct file *, struct dentry *, struct mount *, unsigned flags);
enum share create_shared(struct task *, uint64_t *a, struct spot *, struct mount *, int fd); // open made a new file
bool chunk_free_shared(struct inode *); // of a file nobody can reach any more, false if it is long
