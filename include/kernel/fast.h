// Pieces of the calls in kernel/fast.c. All of them run under a share of the
// kernel lock at least, next to other sharers, so they must not store to
// shared state except atomically. False means that the ordinary call decides.
#pragma once
#include <kernel/vfs.h>

struct cpu;
bool fast_call(struct frame *);
bool fast_plain(struct task *, uint64_t nr);
bool task_alone(struct task *, uint64_t *); // for fast_call, kernel/alone.c
unsigned fast_shared(struct cpu *, struct frame *); // how cpu_enter goes on

// Copies that never fault a page in. arch/common/usercopy.c
bool user_fast(struct space *, uintptr_t va, void *, size_t, bool write);
bool user_fast_string(struct space *, char *, uintptr_t va, size_t);

// Sharers exclude each other from the position of one description.
static inline bool file_claim(struct file *f)
{
    return !__atomic_exchange_n(&f->moving, 1, __ATOMIC_ACQUIRE);
}
static inline void file_unclaim(struct file *f)
{
    __atomic_store_n(&f->moving, 0, __ATOMIC_RELEASE);
}

struct spot {
    struct dentry *dir;
    char name[256];
    bool slash; // more slashes follow
};

int resolve_fast(struct task *, int fd, const char *path, bool follow, struct dentry **, struct mount **,
                 struct spot *); // 1: unknown
bool access_due(struct dentry *, unsigned flags, long now);
size_t attributes_fill(struct task *, struct dentry *, bool extended, void *out);
bool chunk_read_fast(struct space *, struct inode *, uintptr_t, size_t, size_t pos);
bool disk_read_fast(struct space *, struct inode *, uintptr_t, size_t, size_t pos);
bool disk_peek(struct inode *, size_t pos, void *, size_t);
void disk_was_read(struct inode *, size_t from, size_t to);
char *cache_peek(size_t block);
struct channel;
bool pipe_calm(struct channel *, bool write); // nobody polls it and the other end is open
bool pipe_park(struct task *, struct file *, bool write, size_t len); // false: it need not sleep
unsigned handoff(struct cpu *, struct frame *);
void share_wake(struct task *); // a list that was taken off its queue
bool pipe_fast(struct space *, struct file *, uintptr_t, size_t, bool write, long *result);
bool futex_fast(struct task *, uint64_t *);
bool notify_active(void); // someone watches files
