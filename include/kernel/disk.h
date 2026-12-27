// Single virtio disk and its 4 KiB cache. Replay safe requests at EL0,
// resume metadata transactions on their original EL1 stack.
#pragma once
#include <kernel/vfs.h>
extern size_t disk_blocks;
extern struct task *disk_owner;
bool disk_park(struct wait_queue *);
bool disk_serialized(struct task *);
bool disk_protected(struct task *);
bool disk_interrupted(struct task *);
void ext_reap(void);
// Directories are read when somebody looks into them, see kernel/ext4_names.c.
int ext_names(struct dentry *); // may wait for the disk, 0 for other nodes
bool ext_ready(struct dentry *);
extern bool ext_crowded;
void ext_forget(void);
void ext_forget_all(void);
void disk_init(void);
bool disk_irq(unsigned);
void disk_poll(void);
bool disk_spin(void); // wait briefly for a completion without an interrupt
extern struct task *disk_poller; // waits that way, for IOPOLL rings
enum operation { READ_BLOCK, WRITE_BLOCK, FLUSH_DISK = 4 };
// Indexed by read, write, flush. Reported through /proc/diskstats.
extern struct disk_stats {
  uint64_t ios[3], sectors[3], ns[3], busy_ns;
  unsigned inflight;
} disk_stats;
// One request covers adjacent blocks. Check disk_full before submitting.
#define DISK_SLOTS 8
#define DISK_MOST 32 // where the hardware has long queues
extern unsigned disk_slots; // how many there are
#define DISK_SEGMENTS 30
unsigned disk_submit(enum operation, size_t, void *const *, unsigned count);
void disk_kick(void);
bool disk_full(void);
void cache_complete(unsigned slot, bool);
int cache_sync(struct task *);
extern bool cache_behind;
void cache_tick(uint64_t ticks); // periodic write-back, from the timer
void cache_setup(void);
size_t cache_limit(void); // most blocks it takes
bool cache_reclaim(void);
bool cache_mapped(uintptr_t pa); // a store through a mapping may have changed this cached frame
void cache_pinned(uintptr_t pa, bool on); // from pages.c, first and last extra reference
void cache_drop(void);
size_t cache_resident(void); // pages held, almost all reclaimable
int ext_map(struct space *, struct region *, uintptr_t va, unsigned need, struct task *);
int ext_fill(struct inode *, size_t pos);
int ext_load(struct inode *, size_t pos);
bool ext_room(void); // unmaps file pages while the cache has nothing to evict
void ext_dirty(uintptr_t pa);
bool ext_cached(struct inode *, size_t pos);
int ext_prefetch(struct inode *, size_t pos);
void disk_wait(struct task *); // queue for the disk mutex
bool cache_clean(struct task *);
void cache_code(uintptr_t);
bool disk_mounted(void);
int block_copy(size_t, unsigned, void *, size_t, unsigned ahead);
long disk_io(struct task *, struct inode *, uintptr_t, size_t, bool, long *,
             bool);
extern bool ext_writable;
extern unsigned ext_writers;
void files_total(int delta); // of ext_writers
int ext_remount(bool readonly);
int ext_mount(struct dentry *, bool);
int ext_unmount(void);
void journal_unload(void); // the volume is gone
int ext_save(struct inode *);
int ext_fallocate(struct inode *, unsigned, size_t, size_t);
long ext_seek(struct inode *, size_t pos, bool hole);
int disk_writeout(struct inode *, size_t pos, size_t len);
size_t ext_sectors(struct inode *);
bool ext_born(struct inode *, long time[2]); // creation time, if recorded
int ext_block(struct inode *, unsigned, size_t *);
int ext_copy(struct inode *, size_t, void *, size_t);
void ext_stats(unsigned long *);
bool disk_root(bool *readonly);
extern char root_name[], root_uuid[]; // from root=, without /dev/ or PARTUUID=
long ext_write(struct task *, struct inode *, uintptr_t, size_t, size_t, long *, const unsigned char *);
int ext_create(struct dentry *, const char *);
int ext_remove(struct dentry *);
void ext_release(struct inode *);
extern unsigned ext_orphans;           // deleted inodes, in use or not
extern struct ext_inode *ext_dead;     // those that ext_reap can free
static inline bool writable(struct inode *n) {
  return n->sb->kind == TMPFS || n->sb->kind == DEVFS || (n->ext && ext_writable);
}
int ext_rename(struct dentry *, struct dentry *, struct dentry *, const char *);
int ext_swap(struct dentry *, struct dentry *); // RENAME_EXCHANGE
int ext_resize(struct inode *, size_t);

// Blocks of 4 KiB that every machine may cache, more memory allows for more.
// Tests keep a small cache so that eviction and pinning limits stay covered.
#ifdef CONFIG_KTEST
#define CACHE_SLOTS 8192
#else
#define CACHE_SLOTS 65536
#endif
extern bool power_finalizing;
extern struct process *power_caller;
bool power_held(struct task *);
long reboot_call(struct task *, uint64_t *);
void power_poll(void);
void power_timeout(void);
void reap_zombies(void);
