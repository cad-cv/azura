// Pipe buffers shared by pipe_io and the splice family. pipe_put, pipe_peek
// and pipe_drop move kernel data. busy excludes others while a caller parks.
#pragma once
#include <kernel/vfs.h>
#include <kernel/poll.h>

#define DIRECT O_DIRECT // O_DIRECT, packet mode on pipes
#define PIPE_MAX (1UL << 20)
#define PIPE_ATOMIC 4096

struct packet { uint64_t start, end; }; // absolute stream offsets
struct channel {
    unsigned id;
    unsigned readers, writers;
    size_t head, used, capacity;
    struct wait_queue changes, need_reader, need_writer;
    struct edges edges;
    uint64_t told; // stream offset of the end at the last edge
    bool full;     // no room for an atomic write by then
    unsigned writer_opens;
    bool busy;
    unsigned moving; // one sharer of the kernel lock works on it
    uint64_t consumed; // stream offset of head
    unsigned first, packets; // one packet per page of capacity
    char **pages;
};
size_t pipe_room(struct file *);
void pipe_put(struct file *, const void *, size_t);
void pipe_peek(struct channel *, size_t offset, void *, size_t);
void pipe_drop(struct channel *, size_t);
void pipe_changed(struct channel *);
long pipe_resize(struct file *, unsigned long);
long splice_call(struct task *, uint64_t *);
long copy_range(struct task *, uint64_t *);
long readahead_call(struct task *, struct file *, uint64_t *);
