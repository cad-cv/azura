// System V IPC identifiers shared by kernel/sysvshm.c, sysvsem.c and
// sysvmsg.c. ipc_find and ipc_get check keys and permissions.
#pragma once
#include <kernel/ns.h>
#include <kernel/vfs.h>

#define IPC_SLOTS 128
#define IPC_NOWAIT 04000
enum { IPC_RMID, IPC_SET, IPC_STAT, IPC_INFO };
// struct ipc64_perm of Linux arm64.
struct ipc_perm {
    int key;
    unsigned uid, gid, cuid, cgid, mode;
    unsigned short seq, pad;
    unsigned long unused[2];
};
// First member of every object. id is seq * IPC_SLOTS + slot.
struct ipc {
    struct ipc_perm perm;
    int id;
    struct ipc_table *home;
};
struct ipc_table {
    struct ipc *slot[IPC_SLOTS];
    unsigned short seq;
};
enum { IPC_SHM, IPC_SEM, IPC_MSG };
struct ipcns {
    struct ns ns;
    struct ipc_table tables[3];
};
struct ipc_table *ipc_tables(struct task *, unsigned kind); // of the task's namespace
struct ipc_perm ipc_shown(struct task *, const struct ipc *); // in the caller's IDs
typedef long ipc_create(struct task *, struct ipc **, uint64_t size);
long ipc_get(struct task *, struct ipc_table *, int key, unsigned flags, uint64_t size, ipc_create *,
             uint64_t (*have)(struct ipc *));
struct ipc *ipc_find(struct ipc_table *, int id);
bool ipc_access(struct task *, struct ipc *, unsigned mask);
bool ipc_owner(struct task *, struct ipc *);
int ipc_update(struct task *, struct ipc *, const struct ipc_perm *);
void ipc_remove(struct ipc *);
int ipc_highest(struct ipc_table *);
long ipc_now(void);
long ipc_sleep(struct task *, struct wait_queue *, const long *timeout);
long shm_call(struct task *, uint64_t *);
long sem_call(struct task *, uint64_t *);
long msg_call(struct task *, uint64_t *);
void shm_detached(struct inode *);
void sem_exit(unsigned pid);
bool sem_undoing(void); // somebody has to be undone
void shm_proc(struct task *);
void sem_proc(struct task *);
void msg_proc(struct task *);
void shm_free(struct ipc *), sem_free(struct ipc *), msg_free(struct ipc *);
