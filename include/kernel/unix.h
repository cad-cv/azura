// Local endpoints, Linux arm64 socket ABI and shared message queues.
// unix_call dispatches socket operations. unix_io also serves descriptor I/O.
#pragma once
#include <kernel/ns.h>
#include <kernel/vfs.h>

#define STREAM 1
#define DGRAM 2
#define SEQPACKET 5
#define UNIX_CAP 212992
#define MAX_RIGHTS 253
#define PEEK 2
#define CTRUNC 8
#define TRUNC 32
#define DONTWAIT 64
#define WAITALL 256
#define ERRQUEUE 8192
#define NOSIGNAL 16384
#define CMSG_CLOEXEC 0x40000000
#define RDHUP 0x2000

struct address {
    unsigned short family;
    char path[109]; // full sun_path plus the kernel's trailing NUL
};
struct name {
    struct address addr;
    unsigned len;
};
struct cred {
    int pid, uid, gid;
};
struct vector {
    uintptr_t base, len;
};
struct msg {
    uintptr_t name;
    unsigned namelen, pad;
    uintptr_t iov, count, control, space;
    int flags, tail;
};
struct rights {
    unsigned count;
    struct file *files[];
};
struct message {
    struct message *next;
    unsigned refs, offset, size;
    unsigned room; // free bytes behind the data of a TCP message
    unsigned report; // bytes of IP_RECVERR control data at the start of data
    int ttl; // IP_RECVTTL value, zero when not requested
    struct cred sender;
    struct name name;
    struct rights *rights;
    void *owner; // set if payload is lent by the network stack, see net/loop.c
    char *payload;
    char data[];
};
struct connection {
    unsigned refs;
    struct local *end[2]; // weak, cleared before freeing either endpoint
};
// A second network has only its loopback, see net/netns.c.
struct netns {
    struct ns ns;
    unsigned slot; // zero for the first
    bool up;
};
struct local {
    struct netns *net; // counted
    struct inet *inet;
    struct file file;
    struct edges edges;
    struct local *next, *work;
    unsigned ino, type, flying;
    unsigned port; // netlink port ID, zero until bound
    unsigned groups; // that a netlink socket listens to
    bool uevent; // with netlink, the family of udev
    bool netlink, live, queued, listening, bound, rd, wr;
    struct local *first, *last, *sibling;
    unsigned pending, backlog;
    struct dentry *path;
    struct name name, peer;
    struct connection *link;
    unsigned side, destination;
    struct cred owner, peercred;
    int reuse, passcred, sndbuf, rcvbuf, linger[2], error;
    struct message *head, *tail;
    unsigned used, packets;
};

// Types that connect, listen and accept.
static inline bool paired(struct local *s)
{
    return s->type == STREAM || s->type == SEQPACKET;
}

static inline struct cred identity(struct task *t)
{
    return (struct cred){t->proc->pid, t->euid, t->egid};
}

static inline struct cred cred_shown(struct task *t, struct cred c)
{
    return (struct cred){pid_out(t, c.pid), c.uid == -1 ? -1 : (int)uid_out(t, c.uid),
                         c.gid == -1 ? -1 : (int)gid_out(t, c.gid)};
}

struct local *partner(struct local *);
int unix_target(struct task *, struct local *, uintptr_t, unsigned, struct local **);
int autobind(struct local *);
int export_name(struct task *, struct name *, uintptr_t, uintptr_t);
long unix_call(struct task *, uint64_t *);
long unix_io(struct task *, struct file *, uint64_t *);
long batch_call(struct task *, struct file *, uint64_t *);
void batch_args(struct task *, uint64_t *, uint64_t *);
long batch_interrupted(struct task *, long);
long unix_kernel_io(struct task *, struct file *, void *, size_t, bool send);
int unix_events(struct local *);
int unix_ioctl(struct task *, struct file *, uint64_t *);
void unix_proc(struct task *);
void unix_edge(struct local *, unsigned); // counts and wakes, on an absent socket nothing
void unix_collect(void);
void message_put(struct message *);
int import_rights(struct task *, struct msg *, struct message *);
int export_control(struct task *, struct msg *, struct message *, bool, unsigned *);
void drop_rights(struct rights *);
extern struct local *locals;
int unix_option(struct task *, struct local *, uint64_t *);
int unix_shutdown(struct local *, unsigned);
bool unix_room(struct local *);

struct local *socket_alloc(struct netns *, unsigned, unsigned);
static inline struct netns *net_of(struct task *t) { return (struct netns *)t->ns->of[NS_NET]; }
static inline bool net_capable(struct task *t, enum capability cap) { return ns_capable(t, net_of(t)->ns.owner, cap); }
int inet_create(struct local *, int, bool);
void inet_release(struct local *);
long inet_call(struct task *,struct local *,uint64_t *);
int inet_events(struct local *);
bool inet_eof(struct local *);
void inet_credit(struct local *,unsigned);
void inet_unpin(struct message *);
struct message *inet_errqueue(struct local *);
long inet_send(struct task *,struct local *,struct msg *,char *,size_t);
int inet_ioctl(struct task *,uint64_t *);
void inet_proc(struct task *, const char *); // the first network without a task
long uevent_send(struct task *, struct local *, struct msg *, const char *, size_t);
void netlink_port(struct task *, struct local *); // choose one unless it is bound
int netlink_option(struct task *, struct local *, uint64_t *);
long netlink_send(struct task *,struct local *,const char *,size_t);
int netlink_peer(struct task *,uintptr_t,unsigned,unsigned *port,unsigned *groups);
long netlink_call(struct task *,struct local *,uint64_t *);
