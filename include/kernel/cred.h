// Per-thread credentials, capability sets and resource limits.
// capable is the only privilege test. Never compare an ID with zero for that.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum capability {
    CAP_CHOWN, CAP_DAC_OVERRIDE, CAP_DAC_READ_SEARCH, CAP_FOWNER, CAP_FSETID, CAP_KILL,
    CAP_SETGID, CAP_SETUID, CAP_SETPCAP, CAP_LINUX_IMMUTABLE, CAP_NET_BIND_SERVICE,
    CAP_NET_BROADCAST, CAP_NET_ADMIN, CAP_NET_RAW, CAP_IPC_LOCK, CAP_IPC_OWNER, CAP_SYS_MODULE,
    CAP_SYS_RAWIO, CAP_SYS_CHROOT, CAP_SYS_PTRACE, CAP_SYS_PACCT, CAP_SYS_ADMIN, CAP_SYS_BOOT,
    CAP_SYS_NICE, CAP_SYS_RESOURCE, CAP_SYS_TIME, CAP_SYS_TTY_CONFIG, CAP_MKNOD, CAP_LEASE,
    CAP_SETFCAP = 31, CAP_MAC_OVERRIDE, CAP_SYSLOG = 34, CAP_WAKE_ALARM, CAP_LAST = 40
};
#define CAP_ALL ((1UL << (CAP_LAST + 1)) - 1)

struct privileges {
    uint64_t permitted, effective, inheritable, bounding, ambient;
    unsigned securebits;
    bool no_new_privs;
    bool crowded; // a setuid went over RLIMIT_NPROC, the next exec checks again
};
// Computed before an exec commits and shown in its auxiliary vector.
struct exec_creds {
    unsigned uid, euid, gid, egid;
    uint64_t permitted, effective, ambient;
    bool secure, undumpable;
};

enum resource {
    LIMIT_CPU, LIMIT_FSIZE, LIMIT_DATA, LIMIT_STACK, LIMIT_CORE, LIMIT_RSS, LIMIT_NPROC,
    LIMIT_NOFILE, LIMIT_MEMLOCK, LIMIT_AS, LIMITS = 16
};
#define UNLIMITED UINT64_MAX

struct task;
struct process;
struct inode;
struct dentry;
struct superblock;
bool capable(struct task *, enum capability);
void cred_start(struct task *, struct task *parent);
long credentials(struct task *, uint64_t *);
int cred_exec(struct task *, struct inode *, bool nosuid, struct exec_creds *);
void cred_commit(struct task *, const struct exec_creds *);
// Swap in the real IDs for access(2) and put the saved ones back.
struct access_creds { unsigned fsuid, fsgid; uint64_t effective; };
struct access_creds cred_real(struct task *);
void cred_restore(struct task *, struct access_creds);
long capget(struct task *, uintptr_t header, uintptr_t data);
long capset(struct task *, uintptr_t header, uintptr_t data);
bool cred_prctl(struct task *, uint64_t *); // false if the option is not ours
bool task_access(struct task *caller, struct task *target); // PTRACE_MODE_READ_FSCREDS
bool may_signal(struct task *, struct task *target, int sig);

bool fs_group(struct task *, struct inode *);
bool fs_access(struct task *, struct inode *, unsigned mask);
bool fs_owned(struct task *, struct inode *);
unsigned fs_mode(struct task *, struct inode *dir, unsigned mode); // the umask, unless an ACL replaces it
int fs_owner(struct task *, struct dentry *);
int fs_delete(struct task *, struct dentry *);
bool fs_follow(struct task *, struct dentry *link);
bool fs_hardlink(struct task *, struct inode *);
int fs_strip(struct task *, struct inode *);
int fs_chmod(struct task *, struct dentry *, unsigned mode);
int fs_chown(struct task *, struct dentry *, unsigned uid, unsigned gid);

void limits_start(struct process *, struct process *parent);
uint64_t rlimit(struct process *, enum resource);
long limit_call(struct task *, uint64_t *);
void limits_proc(struct process *);
bool limit_processes(struct task *); // true when a clone would exceed NPROC
bool limit_crowded(struct task *);
bool limit_memory(struct task *, uintptr_t start, uintptr_t end, bool data);
void limit_cpu(struct task *);

long uts_call(struct task *, uint64_t *);

