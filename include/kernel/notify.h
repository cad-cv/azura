// File change notifications. VFS code calls notify* after an operation has
// succeeded, inotify instances in kernel/inotify.c queue what they watch.
#pragma once
#include <kernel/vfs.h>
#define N_ACCESS 1
#define N_MODIFY 2
#define N_ATTRIB 4
#define N_CLOSE_WRITE 8
#define N_CLOSE_NOWRITE 0x10
#define N_OPEN 0x20
#define N_MOVED_FROM 0x40
#define N_MOVED_TO 0x80
#define N_CREATE 0x100
#define N_DELETE 0x200
#define N_DELETE_SELF 0x400
#define N_MOVE_SELF 0x800
void notify(struct dentry *, unsigned mask);                           // object and its directory
void notify_entry(struct dentry *, unsigned mask, unsigned cookie);    // directory only
void notify_inode(struct inode *, unsigned mask);                      // object only
void notify_gone(struct inode *);                                      // last reference dropped
void notify_unmount(struct superblock *);
unsigned notify_cookie(void);
long notify_call(struct task *, uint64_t *);                           // inotify system calls
long notify_read(struct task *, struct file *, uint64_t *);
int notify_events(struct file *);
int notify_bytes(struct file *);
void notify_close(struct file *);
