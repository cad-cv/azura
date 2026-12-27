// Operations of anonymous read-only descriptors. struct file carries ops and
// data, file_put frees data after release. See kernel/anonfd.c.
#pragma once
#include <kernel/vfs.h>
#define ANON_BUFFER 4096
struct anon_ops {
    const char *name; // target of /proc/PID/fd
    long (*read)(struct task *, struct file *, void *buf, size_t len, struct wait_queue **);
    int (*events)(struct task *poller, struct file *);
    void (*release)(struct file *);
    bool personal; // events depend on who asks
    long (*ioctl)(struct task *, struct file *, unsigned cmd, uintptr_t arg);
};
int anon_install(struct task *, const struct anon_ops *, void *data, unsigned flags);
long anon_io(struct task *, struct file *, uint64_t *);
