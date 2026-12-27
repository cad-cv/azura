// Per-thread ptrace and seccomp state, embedded in struct task.
// trace.c owns stops, ptrace.c the requests, seccomp.c the filters, clone.h creation.
#pragma once
#define EXITKILL (1u << 20) // PTRACE_O_EXITKILL
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct task;
struct frame;
struct space;
struct file;
struct siginfo;
struct filter;

#define MAX_HW 16 // slots of the Linux regset, hardware has fewer
#define HW_USED 6
struct hw_point { uint64_t addr; unsigned ctrl; };
enum trace_kind { STOP_SIGNAL, STOP_ENTRY, STOP_EXIT, STOP_SECCOMP, STOP_EVENT, STOP_GROUP, STOP_TRAP };
enum trace_phase { OUTSIDE, ENTRY, INSIDE };
// Interrupted system call. x0 and svc rebuild it, code is the Linux -ERESTART value.
struct restart { int code; bool armed; uint64_t svc, nr, x0, deadline; };
struct trace {
    struct task *tracer;   // leader of the tracing process, NULL if untraced
    unsigned options;
    unsigned stop;         // wait status >> 8 while stopped, else zero
    enum trace_kind kind;
    enum trace_phase phase;
    unsigned char mode;    // PTRACE_CONT 7, SYSCALL 24, SYSEMU 31
    bool seized, reported, listening, hardware, step;
    bool trap, group;      // stops to take at the next delivery point
    bool injected;         // resumed from a signal stop, inject holds the signal
    bool exiting, whole;   // EVENT_EXIT taken, whole ends the group
    bool swapped;          // x8 temporarily holds the tracer's number
    bool allowed;          // seccomp stop already answered
    unsigned released;     // vfork child to report as done
    int inject, status, nr;
    uint64_t message, x0, x7, x8, jump;
    struct restart restart;
    struct hw_point hw[2][HW_USED]; // breakpoints, watchpoints
    struct filter *filter;
    unsigned seccomp;      // 0 off, 1 strict, 2 filter
    unsigned data;         // SECCOMP_RET_DATA of a trace stop
};

#define TRACE_FORK 1
#define TRACE_VFORK 2
#define TRACE_CLONE 3
#define TRACE_EXEC 4
#define TRACE_VFORK_DONE 5
#define TRACE_EXIT 6
#define TRACE_SECCOMP 7
#define TRACE_EVENT_STOP 128

// Scheduler and signal hooks.
enum trace_entry { RUN_CALL, SKIP_CALL, LEAVE_CALL };
enum trace_entry trace_syscall(struct task *);
bool trace_work(struct task *);
void trace_signal(struct task *, struct siginfo *);
int trace_injected(struct task *, struct siginfo *);
void trace_interrupted(struct task *, bool restart);
void trace_restart(struct task *);
long trace_resume_call(struct task *, uint64_t *);
void trace_group(struct task *);
void trace_continued(struct task *);
bool trace_exit(struct task *, int status, bool whole);
void trace_exec(struct task *, unsigned tid);
void trace_start(struct task *child, struct task *parent);
void trace_created(struct task *parent, struct task *child, uint64_t flags, unsigned signal);
void trace_event(struct task *, unsigned event, uint64_t message);
void trace_attach(struct task *, struct task *tracer, unsigned options, bool seized);
void trace_detach(struct task *);
void trace_orphans(struct task *leader);
void trace_notify(struct task *, int code, int status);
void trace_release(struct task *);
void trace_continue(struct task *, unsigned request, int sig);
bool trace_allowed(struct task *caller, struct task *target);
static inline bool trace_enabled(const struct trace *c, unsigned event)
{
    return c->tracer && (c->options >> event & 1);
}

long ptrace_call(struct task *, uint64_t *);
long ptrace_arch(struct task *caller, struct task *t, unsigned request, uintptr_t addr, uintptr_t data);
long regset_call(struct task *caller, struct task *t, unsigned type, uintptr_t iov, bool write);
bool trace_info(struct task *, struct siginfo *, bool set);
long vm_transfer(struct task *, uint64_t *);
// Transfers that ignore page protection, as a debugger does.
size_t force_access(struct space *, uintptr_t, void *, size_t, bool write);
long proc_mem(struct task *caller, struct task *t, uintptr_t buf, size_t len, long *pos, bool write);

void debug_load(struct task *);
unsigned debug_count(bool watch);
void debug_clear(struct task *);

long seccomp_call(struct task *, unsigned op, unsigned flags, uintptr_t args);
long seccomp_prctl(struct task *, uint64_t *);
enum trace_entry seccomp_check(struct task *);
void filter_get(struct filter *);
void filter_put(struct filter *);
unsigned filter_count(struct task *);

long clone3_call(struct task *, uint64_t *);
long waitid_call(struct task *, struct frame *);
long pidfd_open(struct task *, unsigned pid, unsigned flags);
int pidfd_create(struct task *, struct task *target, unsigned flags);
void pidfd_bind(struct file *, struct process *, unsigned pid);
void pidfd_edge(struct process *, unsigned events);
void pidfd_reaped(struct process *);
void pidfd_close(struct file *);
struct task *pidfd_task(struct file *);
int pidfd_events(struct file *);
long pidfd_call(struct task *, uint64_t *);
