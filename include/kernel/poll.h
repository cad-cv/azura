// Readiness bits and edge counters shared by poll, select and epoll.
// A pollable object embeds struct edges, points file->edges at it when the
// description is made and calls edge() whenever readiness may have changed.
#pragma once
#include <stdint.h>
#include <stdbool.h>

#define POLL_IN 1
#define POLL_PRI 2
#define POLL_OUT 4
#define POLL_ERR 8
#define POLL_HUP 16
#define POLL_INVALID 32
#define POLL_RDNORM 0x40
#define POLL_WRNORM 0x100
#define POLL_WRBAND 0x200
#define POLL_WRITES (POLL_OUT | POLL_WRNORM | POLL_WRBAND)
#define POLL_ALL (POLL_IN | POLL_OUT | POLL_ERR | POLL_HUP)

struct request;
struct requests { struct request *head, *tail; };
struct edges {
    unsigned in, out, hup;
    unsigned owned; // edge total that the exclusive watch owner took
    void *owner;
    struct watch *watches;   // epoll watches on this object
    struct poll_link *links; // tasks that sleep until it changes
    struct requests requests; // of io_uring, the same, see kernel/uring_wait.c
    unsigned looped; // value of in after a completion of io_uring caused an event
};
struct file;
struct epoll;
struct task;
// One task waiting for one object, see kernel/waitq.c.
struct poll_link {
    struct poll_link *next, **prev;
    struct task *task;
    struct file *file;
};
bool poll_reserve(struct task *, unsigned links);
void poll_add(struct task *, struct file *);
void poll_sleep(struct task *, uint64_t deadline);
void sleep_on_files(struct task *, struct file *, struct file *);
void edges_wake(struct edges *);
void edges_leave(struct file *);
void edge(struct edges *, unsigned events); // count and wake who waits for this object
int poll_events(struct file *);             // current level of one description
void epoll_pass(void);                      // start of a scan, drops memos
int epoll_ready(struct epoll *);
void epoll_sleep(struct epoll *, struct task *, uint64_t deadline);
int epoll_scan(struct epoll *, struct task *, uintptr_t dest, int max);

// IRQs masked. On SMP enter through the shared variants under a share.
// False leaves the call for ordinary dispatch.
bool epoll_fast(struct task *, uint64_t *);
bool event_fast(struct task *, uint64_t *);
bool epoll_shared(struct task *, uint64_t *);
bool event_shared(struct task *, uint64_t *, struct file *);
