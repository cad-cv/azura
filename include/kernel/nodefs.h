// Trees of generated files, used by sysfs. A mount populates directories,
// links and files with ordinary dentries, reads call show, which uses emit.
#pragma once
#include <kernel/vfs.h>
typedef void node_show(struct inode *); // n->arg is the caller's
struct dentry *node_dir(struct dentry *parent, const char *name);
struct dentry *node_file(struct dentry *parent, const char *name, node_show *, uintptr_t arg);
typedef long node_write(struct dentry *, const char *); // 0 or an error
struct dentry *node_store(struct dentry *, node_write *); // makes a file writable
long stream_write(struct task *, struct dentry *, uintptr_t src, size_t len);
struct dentry *node_link(struct dentry *parent, const char *name, const char *target);
void node_text(struct inode *); // shows the constant string in arg
struct dentry *node_path(struct dentry *root, const char *path); // makes missing directories
size_t stream_capture(struct inode *, char *out, size_t size); // what a read would return
long stream_read(struct task *, struct inode *, uintptr_t dst, size_t len, long *pos);

int sysfs_populate(struct dentry *root);
bool sysfs_net(struct dentry *root); // net/sysfs.c
bool input_sysfs(struct dentry *root); // drivers/input_sys.c
bool drm_sysfs(struct dentry *root); // drivers/drm_sys.c
