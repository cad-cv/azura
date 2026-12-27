// Set and watch layout for epoll.c and eventfd.c. A counter transfer
// locks each watching set before it changes the level and reports the edge.
#pragma once
#include <kernel/vfs.h>

// Watches use weak references to open descriptions. Last close removes
// them even across dup, fork and descriptor reuse.
struct event { uint32_t events EPOLL_FIELDS; uint64_t data; } EPOLL_PACKED;
_Static_assert(sizeof(struct event) == EPOLL_EVENT, "epoll ABI");
struct watch {
    struct watch *next, **prev;   // on the watched object
    struct watch *chain;          // same descriptor number, other description
    struct watch *after, *before; // in ep's candidates while queued
    struct epoll *ep;
    struct file *file;
    int fd;
    bool off, queued; // off after one-shot delivery
    unsigned seen; // edge count at the last delivery
    unsigned told; // edge count last passed on to outer sets
    struct event event;
};
struct epoll {
    struct edges edges;
    struct wait_queue sleepers;
    unsigned watches, queued, simple; // pipes and counters have pure readiness checks
    unsigned pass, depth; // memo for one scan or one graph walk
    unsigned exclusive; // delivery also changes the watched object's owner
    struct spin lock;
    bool ready;
    // Candidates whose object changed since they were last found idle.
    struct watch *first, *last;
    struct watch *table[NFILE]; // by descriptor
};

bool edge_quiet(struct edges *);
