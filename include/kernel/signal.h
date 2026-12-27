// Per-thread and shared signals and the Linux arm64 siginfo layout.
// signal_send records events. signal_return handles every EL0 resume.
#pragma once
#include <kernel/vfs.h>

#define BIT_SIG(n) (1UL << ((n)-1))
#define BLOCKABLE (~(BIT_SIG(9) | BIT_SIG(19)))
#define STOPS (15UL << 18)
#define RESTART 0x10000000
#define SIGCHLD 17
struct siginfo {
    int signo, error, code, pad;
    union {
        uintptr_t addr;
        struct { unsigned pid, uid; int status; };
        uint64_t data[14];
    };
};
// A group stop holds a thread, unless a tracer decides when it runs.
extern unsigned cgroup_limits;
bool cgroup_halted(struct task *);
static inline bool held(struct task *t)
{
    return (t->proc->stopped && !t->trace.tracer) || (cgroup_limits && cgroup_halted(t));
}
static inline bool halted_task(struct task *t)
{
    return t->trace.stop || held(t);
}
void signal_init(struct task *, struct task *);
void signal_exec(struct task *);
long signal_call(struct task *, uint64_t *);
static inline uint64_t pending(struct task *t)
{
    return t->pending | t->proc->pending;
}
int signal_direct(struct task *, struct siginfo);
int signal_send(struct task *, struct siginfo);
int signal_queue(struct task *, struct siginfo, bool direct); // 1 queued, 0 ignored, -EAGAIN busy
void signal_group(unsigned, int);
void signal_note(struct task *, struct siginfo);
void signal_child(struct task *, int, int);
void signal_tick(void);
void signal_return(struct task *);
void signal_discard(struct task *, int);
int signal_take(struct task *, uint64_t, struct siginfo *);
void signal_mask(struct task *, uint64_t);
void signal_unmask(struct task *);
bool signal_core(int);
bool signal_fault(struct task *, uint64_t, uintptr_t);
bool signal_frame(struct task *, struct siginfo *);
bool altstack_active(struct task *);
struct altstack altstack_state(struct task *);
uintptr_t signal_stack(struct task *, int sig); // where the frame goes, 0 if nowhere
void sigreturn(struct task *);
long altstack_call(struct task *, uint64_t *);
bool orphaned(unsigned);
