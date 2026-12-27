// In-memory namespace, shared open files and syscall helpers.
// Lookup results are borrowed until a namespace mutation or context switch.
#pragma once
#include <kernel/user.h>
#include <kernel/poll.h>
#include <kernel/spin.h>
#include <arch/abi.h>
#define PATHLEN 4096
#define CWD (-100)
#define DIR 0040000
#define SOCK 0140000
#define FIFO 0010000
#define REG 0100000
#define LINK 0120000
#define CHR 0020000
#define BLK 0060000
#define TYPE(d) ((d)->node->mode & 0170000)
// Linux open flags. Those that differ are in arch/abi.h.
#define O_CREAT 0100
#define O_EXCL 0200
#define O_TRUNC 01000
#define CLOEXEC 02000000
#define APPEND 02000
#define PIPE_CAPACITY 65536
#define NONBLOCK 04000
#define O_NOATIME 01000000
#define PATH_ONLY 010000000
enum device { NORMAL, NUL, ZERO, FULL, RANDOM, SERIAL, KMSG, PTMX, PTS, RAMFB, EVDEV, DEV_FD, VDA, CDEV };
// Half of the RAM beyond the first GiB, at least 128 MiB.
#define TMPFS_PAGES (ram_size > 5UL << 28 ? (ram_size - (1UL << 30)) / PAGE_SIZE / 2 : 32768)
struct inode;
void input_init(void);
bool input_irq(unsigned);
int input_nodes(struct dentry *);
void input_proc(void);
long input_head(struct file *);
int input_events(struct file *);
struct edges *input_edges(struct file *);
long input_read(struct task *, struct file *, uintptr_t, size_t, bool);
int input_ioctl(struct space *, struct file *, unsigned, uintptr_t);
void fb_init(void);
int fb_ioctl(struct space *, unsigned, uintptr_t);
enum fs_kind { TMPFS, DEVFS, PROCFS, EXT4, SYSFS, SHMFS, CGROUPFS, NSFS }; // SHMFS backs shared memory without a name
struct mount;
struct superblock {
    enum fs_kind kind;
    unsigned dev;
    size_t used, limit; // pages of a tmpfs, limit 0 means the default
    bool noatime, readonly;
    unsigned mounts, covers; // covers: mount points inside, counted for procfs
    struct dentry *root;
    struct superblock *next;
    void *info; // PID namespace of a procfs
    const char *type; // shown instead of the usual name
    char source[64];
};
#define MAP_PARTS 8
struct inode {
    struct spin lock; // for sharers of the kernel lock, see inode_edit
    unsigned seq;     // odd while one of them changes the rest
    struct superblock *sb;
    unsigned ino, mode, uid, gid, links, refs;
    unsigned pid, fdnum;
    unsigned writers; // open descriptions that may write a regular file
    unsigned maps; // regions backed by this inode
    struct region *mapped[MAP_PARTS]; // lists of them, each for some of the CPUs, see MAPPED_EACH
    bool swap; // a swap area, nobody may write or resize it
    bool pinned; // the kernel keeps pointers to these pages, never punch them
    enum device device;
    unsigned rdev; // stored number, stat shows device_number()
    struct channel *fifo;
    struct ext_inode *ext;
    struct mark *marks; // inotify watches
    struct extra *extra; // ACLs, file capabilities and memory attributes, see xattr.h
    char ***pages;
    size_t size;
    long times[6];
    void (*show)(struct inode *); // generated content, see nodefs.h
    long (*store)(struct dentry *, const char *);
    uintptr_t arg;
};
struct dentry {
    struct inode *node;
    struct dentry *parent, *children, *next, *hash_next;
    struct dentry **back; // what points to it among the children of its parent
    unsigned refs, hash, mounts; // mounts that cover it, in any namespace
    long cookie, newest; // its place in the directory, and that of its youngest child
    bool removed;
    char name[256];
};
struct file {
    struct dentry *entry;
    struct mount *mnt; // NULL without a path
    struct channel *pipe;
    struct epoll *ep;
    struct counter *counter;
    unsigned pidfd, pid_serial; // see kernel/pidfd.c, zero for other files
    struct pidwatch *watch;
    struct ring *uring;
    struct local *socket;
    struct notify *notify;
    bool opened; // reported to watchers, so report the close
    struct edges *edges; // set for every pollable description
    unsigned refs, flags;
    unsigned writer_generation;
    struct tty *tty;
    void *driver; // private to the cdev
    bool master;
    unsigned tty_generation;
    const struct anon_ops *ops; // timerfd, signalfd
    void *data;
    long pos;
    unsigned moving; // pos belongs to one sharer of the kernel lock
};
// Contents come from the kernel, nobody writes them.
static inline bool synthetic(struct inode *n)
{
    return n->sb->kind == PROCFS || n->sb->kind == SYSFS || n->sb->kind == CGROUPFS || n->sb->kind == NSFS;
}
struct lookup {
    struct file *anonymous;
    struct dentry *entry, *parent;
    struct mount *mnt; // of entry, or of parent if there is no entry
    char name[256];
    bool trailing;
};
void *memcpy(void *, const void *, size_t);
void *memmove(void *, const void *, size_t);
int memcmp(const void *, const void *, size_t);
void *memset(void *, int, size_t);
size_t length(const char *);
bool same(const char *, const char *);
int user_path(struct task *, uintptr_t, char *);
int resolve(struct task *, int, const char *, bool follow, struct lookup *);
int lookup(struct task *, int, const char *, bool follow, struct dentry **);
int lookup_path(struct task *, int, const char *, bool follow, struct lookup *);
int path_of(struct task *, struct dentry *, char *);
int target(struct task *, struct dentry *, char *);
enum timestamp { ACCESS = 1, MODIFY = 2, CHANGE = 4 };
void stamp(struct inode *, unsigned);
const char *chunk(struct inode *, size_t);
char *chunk_fill(struct inode *, size_t);
bool chunk_present(struct inode *, size_t);
bool chunk_write_shared(struct inode *, struct space *, uintptr_t from, size_t len, size_t pos);
void chunk_punch(struct inode *, size_t lo, size_t hi);
long file_io(struct task *, struct file *, uintptr_t p, size_t len, bool write, long *offset, bool partial);
long file_vector(struct task *, struct file *, uint64_t *a);
long file_vector2(struct task *, struct file *, uint64_t *a);
void accessed(struct dentry *, unsigned flags); // after a read, with the open flags
bool inode_peek(struct inode *, size_t, void *, size_t); // only what is in memory, for sharers
int inode_copy(struct inode *, size_t, void *, size_t, bool);
struct exec_args {
    const char *const *kernel[2];
    uintptr_t user[2];
    const struct exec_creds *creds;
    char *interp; // PATHLEN bytes, or NULL for the holder of the kernel lock
};
int collect_args(struct image *, struct task *, const struct exec_args *);
int elf_exec(struct image *, struct task *, struct inode *, struct dentry *, const char *,
             const struct exec_args *);
bool elf_inode(struct image *, struct inode *, const char *const [], const char *const []);
int resize(struct inode *, size_t);
struct dentry *create(struct dentry *, const char *, unsigned, struct inode *);
unsigned node_number(void);
void retain(struct dentry *);
void release(struct dentry *);
void detach(struct dentry *);
void attach(struct dentry *, struct dentry *, const char *);
struct dentry *names_find(struct dentry *parent, const char *);
bool names_room(struct dentry *parent, const char *); // a sharer may attach that
bool dentry_grab(struct dentry *); // retain for a sharer that found it by name
// What a sharer of the kernel lock changes in an inode, it changes under the
// lock of the inode. Others may read size, times, links and the block map
// without it, if inode_seen confirms that nothing changed since inode_look. The
// holder of the kernel lock needs none of this.
static inline void inode_lock(struct inode *n) { spin_lock(&n->lock, RANK_INODE); }
static inline void inode_unlock(struct inode *n) { spin_unlock(&n->lock); }
static inline void inode_edit(struct inode *n)
{
    __atomic_store_n(&n->seq, n->seq + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE); // the odd number comes before the changes
}
static inline void inode_done(struct inode *n)
{
    __atomic_store_n(&n->seq, n->seq + 1, __ATOMIC_RELEASE);
}
static inline unsigned inode_look(struct inode *n)
{
    return __atomic_load_n(&n->seq, __ATOMIC_ACQUIRE);
}
static inline bool inode_seen(struct inode *n, unsigned seq)
{
    __atomic_thread_fence(__ATOMIC_ACQUIRE); // what was read comes before this look
    return !(seq & 1) && __atomic_load_n(&n->seq, __ATOMIC_RELAXED) == seq;
}
static inline bool mounted(struct dentry *d) // the root of a filesystem
{
    return !d->parent;
}
bool mnt_readonly(struct mount *);
int fs_populate(struct dentry *root, enum fs_kind);
void vfs_init(void);
bool reserve_fd(struct task *, unsigned);
bool files_init(struct task *, struct task *);
void files_writer(struct file *, int delta); // one more or less open for writing
void locks_close(struct task *, struct file *);
bool locks_none(struct task *, struct file *); // locks_close would find nothing
bool locks_owned(unsigned pid);
void log_char(char);
long log_call(struct task *, uint64_t *);
long log_io(struct space *, uintptr_t, size_t, long *, bool);
long lock_call(struct task *, struct file *, uint64_t *);
void files_close(struct task *, bool exec);
struct file *getfile(struct task *, int);
int bind_fd(struct task *, int, struct file *, bool);
void file_put(struct file *);
int install(struct task *, struct dentry *, unsigned);
int install_at(struct task *, struct mount *, struct dentry *, unsigned);
int close_fd(struct task *, int);
long close_range(struct task *, unsigned, unsigned, unsigned);
long pipe_create(struct task *, uintptr_t, unsigned);
void pipe_release(struct file *);
long pipe_io(struct task *, struct file *, uint64_t *);
int fifo_open(struct task *, int);
int pipe_available(struct file *);
bool pipe_paired(struct file *);
int pipe_events(struct file *);
long event_create(struct task *, unsigned, unsigned);
long event_io(struct task *, struct file *, uint64_t *);
int event_events(struct file *);
void event_signal(struct file *);
int poll_file(struct task *, struct file *);
long epoll_control(struct task *, uint64_t *);
void epoll_close(struct file *);
long poll_call(struct task *, uint64_t *);
long poll_ready(struct task *);
long sendfile_call(struct task *, struct file *, uint64_t *);
long files_call(struct task *, uint64_t *);
long metadata_call(struct task *, uint64_t *);
long namespace_call(struct task *, uint64_t *);
extern struct dentry *vfs_root;
void node_device(struct inode *, unsigned rdev); // number and driver of a device node
bool early_init(void); // the boot archive has its own /init

struct dentry *proc_lookup(struct task *, struct dentry *, const char *);
struct dentry *proc_next(struct dentry *, long *);
void proc_cleanup(void);
int proc_link(struct task *, struct dentry *, char *);
struct file *proc_file(struct dentry *);
bool proc_jump(struct task *, struct dentry *, struct mount **, struct dentry **);
long proc_write(struct task *, struct dentry *, uintptr_t, size_t, long *);
size_t file_size(struct dentry *);
long proc_memory(struct task *, struct dentry *, uintptr_t, size_t, long *, bool);
long proc_read(struct task *, struct dentry *, uintptr_t, size_t, long *);
struct task *proc_task(unsigned);
bool proc_private(struct task *, struct dentry *);
unsigned pipe_id(struct file *);
void proc_mounts(struct task *reader, struct task *, const char *name);
void emit(const char *, ...);
long memfd_call(struct task *, uintptr_t name, unsigned flags); // kernel/memfd.c
bool memfd_refuses(struct inode *, size_t size, bool data);
long memfd_seals(struct file *, bool add, unsigned seals);
int memory_fallocate(struct inode *, unsigned mode, size_t pos, size_t len);
struct usage { size_t pages, rss, file, shmem, text, data, stack, locked, swap; }; // pages
struct usage memory_usage(struct task *);
void memory_status(const struct usage *);
bool memory_proc(struct task *, const char *name);
const char *shared_name(struct inode *);
extern unsigned created_tasks;
extern long cached_pages;
