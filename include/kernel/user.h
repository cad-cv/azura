// EL0 images, exception frames and processes.
// run_tasks starts init and optional peers. clone adds children at runtime.
#pragma once
#include <kernel/errno.h>
#include <kernel/mm.h>
#include <kernel/cred.h>
#include <kernel/trace.h>
#include <kernel/poll.h>
#include <arch/frame.h>
#include <kernel/spin.h>
struct dentry;
struct region;

#define USER_TOP (1UL << 39)
#ifdef CONFIG_KTEST
#define USER_STACK (16UL * PAGE_SIZE)
#else
#define USER_STACK (2048UL * PAGE_SIZE)
#endif
struct region;
// The page behind each top table. Whoever knows the root of a space finds its
// regions and its lock here, also while the space itself moves.
#define ROOT_PAGES 2
struct layout {
    struct spin lock;       // for sharers of the kernel lock: tables, regions and struct space
    unsigned changing;      // nobody may enter this space, see cpu_attach
    struct region *regions; // sorted
    struct region *recent;  // last hit of region_find
    struct region *near;    // searches at higher addresses start here
    struct { uintptr_t span; uint64_t *table, *parent; } last; // leaf table found last, see walk
    struct layout *next, **prev; // in the list of the CPU that made it
    unsigned part;               // which list that is
    uintptr_t root;
};
extern struct layout no_layout;
struct layout *
layout_next(struct layout *); // of all, for the holder of the kernel lock. NULL is before the first and behind the last
static inline struct layout *layout_of(uintptr_t root)
{
    return root ? (struct layout *)direct(root + PAGE_SIZE) : &no_layout;
}
void space_lock(struct space *);
void space_unlock(struct space *);
struct space {
    uintptr_t root, stack; // stack: initial SP, RLIMIT_STACK counts from it
    uint64_t parts; // of the root table, as in arch/pte.h
    bool oom;
    unsigned blocks;  // 2 MiB blocks mapped, each with a page in spares, see arch/common/block.c
    uintptr_t spares;
    uint64_t dense; // bit n-1: the last private mapping of n pages was mostly used
    unsigned char samples; // mappings that fault_expect looked at
    unsigned char forks; // space_copy forgets old HOT pages now and then
    struct snapshot *snapshot;
};
struct image {
    unsigned users;
    bool busy, private_barrier;
    struct space space;
    uintptr_t entry, sp;
    uintptr_t heap_start, brk;
    unsigned lock_future; // R_LOCKED after mlockall(MCL_FUTURE)
    unsigned mdwe;        // PR_SET_MDWE bits, 1 refuses to make memory executable
    uintptr_t vdso;       // see kernel/vdso.h
};
void *user_page(struct space *, uintptr_t va, bool write, bool exec);
// For sharers of the kernel lock too, while space_plain() holds. The caller has
// taken the space from everyone else and needs no lock: no task runs in it, no
// CPU has it as cpu->root with user set, nothing points to it but struct layout.
void space_free(struct space *);
bool space_plain(void); // neither swap nor userfaultfd, which know spaces and leaves
int copy_from_user(struct space *, void *dst, uintptr_t src, size_t len);
long string_from_user(struct space *, char *dst, uintptr_t src, size_t len);
int copy_to_user(struct space *, uintptr_t dst, const void *src, size_t len);
int user_cas(struct space *, uintptr_t, unsigned *old, unsigned new);
bool elf_load(struct image *, const void *, size_t, const char *const argv[],
              const char *const envp[]);

#define NFILE 1024
#define INLINE_FDS 64
#ifdef CONFIG_KTEST
#define MAX_TASKS 128
#define MAX_CPUS 8
#else
#define MAX_TASKS 32768 // task_limit is lower with little RAM
#define MAX_CPUS 1024
#endif
struct cpuset { uint64_t word[(MAX_CPUS + 63) / 64]; };
#define STACK_PAGES 4
#define TASK_PAGES (STACK_PAGES + 4) // EL1 stack followed by the signal inbox
enum task_state { READY, RUNNING, WAITING, ZOMBIE };
struct wait_queue { struct task *head; };
void sleep_on(struct task *, struct wait_queue *, uint64_t deadline);
void wake_all(struct wait_queue *);
void cancel_wait(struct task *);
struct signal_action { uint64_t handler, flags, restorer, mask; };
struct altstack { uintptr_t sp; int flags, pad; size_t size; };
enum sleep_kind { NONE, RETRY, CHILD, FIFO_OPEN, DELAY, POLLING, SUSPEND, SIGWAIT, FUTEX, IPC, PAGING };
struct futex_key { uintptr_t root, addr, va; }; // root is the inode of a shared page
long futex_call(struct task *, uint64_t *);
void futex_exit(struct task *);
int futex_prepare(struct task *, bool group); // 0, or FAULT_BLOCKED while a page futex_exit needs is on its way
struct itimer { uint64_t expires, interval; };
// Where the paths of a process start, one for all that clone with CLONE_FS made
// from each other. Only the holder of the kernel lock changes it, except that
// owners come and go under a share and umask takes no lock (kernel/alone.c).
struct fs {
    unsigned refs, umask;
    struct dentry *root, *cwd;
    struct mount *rootmnt, *cwdmnt;
};
extern struct fs no_fs; // all NULL, of processes that are over
struct process;
struct fs *fs_copy(const struct fs *); // NULL without memory
void fs_put(struct fs *);
void fs_share(struct process *, struct process *with);
void fs_exit(struct process *);
static inline bool fs_shared(const struct fs *fs) // with another process, threads do not count
{
    return __atomic_load_n(&fs->refs, __ATOMIC_RELAXED) > 1;
}
struct process {
    unsigned refs, pid, ppid;
    struct task *head;
    struct image *mm;
    uint64_t system_ns, user_ns, children_system, children_user;
    uint64_t stack_limit, stack_hard, fd_limit, fd_hard;
    uint64_t fsize_limit, fsize_hard;
    uint64_t nproc_limit, nproc_hard;
    uint64_t limits[LIMITS][2]; // the ones without a field above
    unsigned pgid, sid;
    bool leader, execed, reported, continued;
    bool undumpable; // changed IDs, so other processes may not look inside
    struct task *lender;
    struct tty *ctty;
    int stopped;
    struct signal_action actions[65];
    uint64_t pending;
    struct itimer itimers[3]; // REAL on the monotonic clock, VIRTUAL and PROF on CPU time
    struct posix_timer *timers;
    int next_timer;
    struct task *parent, *children, *sibling;
    struct file **files, *small[INLINE_FDS];
    unsigned capacity, high_count;
    uint64_t cloexec[NFILE / 64];
    struct fs *fs;
    struct dentry *exe;
    struct mount *exemnt;
    struct pidns *pidns;  // NULL in a test before the first process
    struct cgroup *cgroup;
    int death_signal;     // PR_SET_PDEATHSIG
    bool subreaper;
    short oom_adjust;
    uint64_t cgroup_user, cgroup_system; // run time before it joined its group
    unsigned lingering;   // exited threads their tracer has not collected
    unsigned serial;      // tells apart processes that reuse a PID
    unsigned exit_signal; // sent to the parent, zero for none
    unsigned personality;
    struct pidwatch *watch; // shared with its pidfds, see kernel/pidfd.c
};
// User memory whose contents were copied when a request was submitted.
struct stage { uintptr_t at; size_t len; void *data; };
#define LENT (-0x7fff0001)
int stable_from_user(struct task *, void *, uintptr_t, size_t);
int stable_to_user(struct task *, uintptr_t, const void *, size_t); // knows the header of recvmsg
struct task {
    // Boot inputs before run_tasks binds the process.
    struct image image;
    struct dentry *root, *cwd, *exe;
    struct process *proc;
    void (*thread)(void);
    struct frame *saved;
    uintptr_t stack;
    unsigned ticks, tid, slot, fsuid, fsgid;
    unsigned uid, euid, suid, gid, egid, sgid, ngroups;
    unsigned supplementary[64];
    struct privileges priv;
    struct userns *user;
    struct nsset *ns;
    bool pinned;       // to the CPUs of affinity
    struct cpuset affinity;
    int nice, policy, rt_priority;
    bool reset_on_fork;
    uint64_t vruntime, charged; // weighted run time, see kernel/priority.c
    struct cpu *cpu;   // set while RUNNING, cleared by next or evict
    uint64_t started, system_ns, user_ns;
    char comm[16];
    uint64_t pending;
    struct altstack alt;
    uint64_t oldmask, waitset;
    enum sleep_kind sleeping;
    bool temporary, vfork_wait, bad_buffer, bad_fd;
    enum task_state state;
    uintptr_t clear_tid;
    uintptr_t robust;
    struct futex_key key;
    unsigned bitset;
    uint64_t sigmask;
    uint64_t wake;
    bool wall; // wake follows clock_settime
    uint64_t deadline;
    struct wait_queue *queue;
    struct task *wait_next, **wait_prev;
    struct poll_link *links, near[4]; // objects a poll waits for, near while they fit
    unsigned nlinks;
    size_t progress;
    uintptr_t cold, coldroot; // a copy in this syscall failed only for lack of this page
    unsigned coldneed;
    uintptr_t trapped; // address of the EL0 fault being handled
    struct range { uintptr_t lo, hi; } populate; // before the next return to EL0
    unsigned batch; // messages done by a restarted sendmmsg or recvmmsg
    struct file *entered; // the ring io_uring_enter waits on, closing its descriptor does not end that
    int status;
    struct trace trace;
    // Set only on the stand-in that runs io_uring requests.
    struct file *lent;          // what descriptor LENT means
    const struct stage *stage;  // arguments copied at submission
};
// The SVC of a sleeping call will execute again.
static inline bool rewound(const struct task *t)
{
    return t->sleeping == RETRY || t->sleeping == CHILD || t->sleeping == POLLING || t->sleeping == IPC ||
           t->sleeping == PAGING;
}
void task_dump(void);
bool run_tasks(struct task *, size_t count);
void syscall(struct task *, struct frame *);
long arch_call(struct task *, uint64_t *); // the rest, mostly to say ENOSYS
void decode(uint64_t esr);
bool irq_dispatch(const uint64_t *);
void timer_setup(void);

bool user_mapped(struct space *, uintptr_t);
struct inode;
int cow_write(struct space *, uintptr_t);
bool user_root(struct space *);
void space_own(struct space *, bool on); // while only this CPU knows it
enum { OF_FILE = 1, IS_SHARED = 2, HELD_BACK = 4, OWNED = 8 };
unsigned user_vacant(struct space *, uintptr_t va, unsigned n);
bool user_map(struct space *, uintptr_t va, uintptr_t pa, unsigned prot, unsigned how);
void user_map_near(struct space *, uintptr_t va, const uintptr_t *frames, unsigned n, unsigned prot, unsigned how);
unsigned user_allows(struct space *, uintptr_t); // also 8 present, 16 COW, 32 shared, 64 swapped
void user_writable(struct space *, uintptr_t);
void user_touch(struct space *, uintptr_t);
bool user_unswap(struct space *, uintptr_t va, uintptr_t pa, unsigned prot);
uint64_t user_entry(struct space *, uintptr_t);
bool user_hollow(struct space *, uintptr_t va); // nothing mapped in this 2 MiB, not even a table
bool user_block_map(struct space *, uintptr_t va, uintptr_t pa, unsigned prot);
bool huge_fault(struct space *, struct region *, uintptr_t va, unsigned need);
bool huge_sysfs(struct dentry *root);
extern struct huge_stats { uint64_t filled; } huge_stats;
uintptr_t user_frame(struct space *, uintptr_t);
unsigned user_zap(struct space *, uintptr_t, uintptr_t, bool file);
bool user_move(struct space *, uintptr_t from, uintptr_t to, size_t);
// kinds counts pages by [mapped more than once][dirty], pss is in bytes.
struct resident { size_t total, file, pss, swap, huge, kinds[2][2]; };
struct resident user_resident(uintptr_t root, uintptr_t, uintptr_t);
void user_forget(struct space *);
size_t user_remove(struct space *, uintptr_t, uintptr_t); // returns the number of leaves
void user_protect(struct space *, uintptr_t, uintptr_t, unsigned);
long vm_call(struct task *, uint64_t *);
uint64_t monotonic_ns(void);
long time_call(struct task *, uint64_t *);
long random_read(struct space *, uintptr_t, size_t, unsigned);
bool random_bytes(void *, size_t); // at most 64, for sharers too
bool random_word(uint32_t *); // false without a source

// dst gets a copy of src. For sharers too: false then also stands for whatever
// needs the kernel lock, and nothing but copy-on-write marks changed. A sharer
// holds the lock of src, and none of a later rank. dst belongs to the caller
// alone and needs no lock.
bool space_copy(struct space *dst, struct space *src);
extern struct task *processes[MAX_TASKS];
extern unsigned task_end, task_limit; // behind the last slot in use, most slots that may be
void task_slot(unsigned slot, struct task *); // the only way to fill or empty one
extern uint64_t task_map[MAX_TASKS / 64];     // slots in use
// Slots the scheduler has to look at: tasks that are READY, have a signal or
// were stopped. It clears those it finds asleep with nothing to do.
extern uint64_t look_map[MAX_TASKS / 64];
extern uint64_t timed_map[MAX_TASKS / 64];    // slots that may sleep with a deadline
unsigned look_next(unsigned from, unsigned to);
void task_look_group(struct process *);
void task_look_all(void);
static inline void task_look(struct task *t)
{
    uint64_t bit = 1UL << t->slot % 64, *word = &look_map[t->slot / 64];
    if (!(__atomic_load_n(word, __ATOMIC_RELAXED) & bit))
        __atomic_fetch_or(word, bit, __ATOMIC_SEQ_CST);
}
static inline void task_overlook(struct task *t)
{
    __atomic_fetch_and(&look_map[t->slot / 64], ~(1UL << t->slot % 64), __ATOMIC_SEQ_CST);
}
static inline void task_ready(struct task *t)
{
    t->state = READY;
    task_look(t);
}
static inline void task_timed(struct task *t)
{
    timed_map[t->slot / 64] |= 1UL << t->slot % 64;
}
struct siginfo;
struct siginfo *slot_info(unsigned slot); // the last signal for its tracer
void *slot_inbox(unsigned slot);          // signals of the process that started there
#define TASK_EACH(i)                                                \
    for (unsigned word_ = 0, i; word_ * 64 < task_end; word_++)      \
        for (uint64_t bits_ = task_map[word_];                       \
             bits_ && (i = word_ * 64 + __builtin_ctzl(bits_), true); bits_ &= bits_ - 1)
bool tid_used(unsigned);
bool task_start(struct task *, unsigned slot, struct task *parent);
void thread_exit(struct task *, int);
void retire_peers(struct task *);
struct task *exec_leader(struct task *);
void task_exit(struct task *, int status);
void task_fault_exit(struct task *, int, uintptr_t);
long task_clone(struct task *, uint64_t *);
long task_wait(struct task *, struct frame *);
void task_reap(struct task *);
void exit_notify(struct task *);
struct clone { // clone and clone3 share this form
    uint64_t flags, stack, tls;
    uintptr_t parent_tid, child_tid, pidfd;
    unsigned signal, tid;
    int set_tid[8], cgroup; // innermost PID namespace first
    unsigned set_count;
};
long clone_task(struct task *, struct clone *);
struct image *new_image(struct image); // NULL without memory
void images_free(void);
void places_prepare(void);
void places_free(void);
void lose_image(struct image *);         // one whose space was never filled
void drop_image(struct task *);
void put_image(struct image *);         // one user less
void leave_image(struct task *);        // the same for its own, without waking a lender
struct image *mm_lock(struct task *);
void mm_unlock(struct image *);
void mm_changed(uintptr_t root, uintptr_t start, uintptr_t end, unsigned prot);
bool mm_unused(struct task *, uintptr_t start, uintptr_t end, unsigned prot); // a sharer asks this first
long task_exec(struct task *, struct frame *);
void collect_stack(void);
uint64_t realtime_offset(void);
bool vdso_map(struct image *);

struct arg_page {
    struct arg_page *next;
    size_t used;
    char data[PAGE_SIZE - sizeof(struct arg_page *) - sizeof(size_t)];
};
struct snapshot {
    unsigned refs, args, env, aux_bytes;
    uint64_t aux[32];
    struct arg_page *first, *last;
    unsigned argc, count;
};
// TEXT is an IMAGE whose pages are shared with the disk cache.
enum region_kind { IMAGE, TEXT, STACK, HEAP, MAPPING, VDSO };
enum { R_SHARED = 1, R_RDONLY = 2, R_LOCKED = 4, R_NOFORK = 8, R_WIPE = 16, R_NORESERVE = 32, R_NODUMP = 64,
       R_MERGE = 8192, // see kernel/ksm.c
       R_MISSING = 2048, R_GUARD = 4096, // what uffd is asked about
       R_HUGE = 512, R_NOHUGE = 1024,
       R_KIN = 256, // copied from locked memory, swapping pages still shared with it frees nothing
       R_FIXED = 128 }; // filled by region_fill for good, no fault adds a page and no pressure drops one
struct region {
    struct region *next;
    uintptr_t root, start, end, offset;
    struct dentry *file;
    struct uffd *uffd;
    enum region_kind kind;
    unsigned prot, flags, part; // part: which list of the inode has it
    struct area_name *name; // from PR_SET_VMA_ANON_NAME, counted
    struct region *peer, **peer_prev; // others of the same file; the inode starts the list
};
// All regions that map an inode, for the holder of the kernel lock.
#define MAPPED_EACH(r, n)                             \
    for (unsigned part_ = 0; part_ < MAP_PARTS; part_++) \
        for (struct region *r = (n)->mapped[part_]; r; r = r->peer)
static inline struct region **regions_of(uintptr_t root)
{
    return &layout_of(root)->regions;
}
struct region *region_find(uintptr_t root, uintptr_t va);
struct region *region_after(uintptr_t root, uintptr_t va);
bool region_vacant(uintptr_t root, uintptr_t, uintptr_t);
bool region_covers(struct space *, uintptr_t, uintptr_t);
bool region_map(struct space *, const struct region *);
bool region_unmap(struct space *, uintptr_t, uintptr_t);
typedef uintptr_t page_source(size_t offset); // frame behind a byte of the object, never 0
bool region_fill(struct space *, const struct region *, page_source *);
int region_protect(struct space *, uintptr_t, uintptr_t, unsigned);
struct area_name { struct area_name *next; unsigned refs; char text[80]; };
void area_name_put(struct area_name *);
int region_name(struct space *, uintptr_t, uintptr_t, struct area_name *);
long area_prctl(struct task *, const uint64_t *a); // PR_SET_VMA
long mdwe_prctl(struct image *, const uint64_t *a);
static inline unsigned mdwe_inherit(const struct image *im) { return im->mdwe & 2 ? 0 : im->mdwe; }
bool mdwe_denies(struct image *, uintptr_t lo, uintptr_t hi, unsigned prot); // for mprotect
bool region_flag(struct space *, uintptr_t, uintptr_t, unsigned set, unsigned clear);
bool region_copy(struct space *, struct space *);
void region_free(struct space *);
bool region_text(struct inode *, bool shared);
void region_zap(struct inode *, size_t, size_t, bool lost);
unsigned region_unpin(unsigned);

// Results of space_fault besides 0. BLOCKED: t sleeps, or must retry later.
enum { FAULT_BUS = -5, FAULT_BLOCKED = -11, FAULT_OOM = -12, FAULT_ACCESS = -13, FAULT_MAP = -14, FAULT_DISK = -16 };
#define REPLAY (-4096L) // the call waits for a page and starts over
int space_fault(struct space *, uintptr_t va, unsigned need, struct task *);
void fault_expect(struct space *, struct region *);
int fault_resolve(struct task *, uintptr_t va, unsigned need);
int fault_remote(struct task *, struct space *, uintptr_t va, unsigned need);
int fault_syscall(struct task *);
void run_syscall(struct task *, struct frame *);
int user_ready(struct task *, uintptr_t va, size_t, unsigned need);
bool pages_ready(struct task *, uintptr_t va, size_t);
bool copy_later(struct task *, size_t done); // then return REPLAY, the call goes on at t->progress
bool copy_cold(void); // the last failed user copy of this call lacked a page
int fault_park(struct task *, uintptr_t va, size_t, unsigned need);
extern unsigned fault_parks; // calls of it that waited
struct space *space_live(uintptr_t root);
void fault_populate(struct task *);
uintptr_t vm_hole(struct space *, uintptr_t hint, size_t);
int memory_short(struct task *);
uintptr_t frame_alloc(void);
bool frame_spare(void);
void region_grow(struct region *, uintptr_t start);
size_t memory_committed(void);
long advise_call(struct task *, uint64_t *);
long lock_memory(struct task *, uint64_t *);
long remap_call(struct task *, uint64_t *);
struct dentry *shared_memory(size_t);
long sysv_call(struct task *, uint64_t *);

int system_info(struct task *, uintptr_t);
void load_tick(void);
