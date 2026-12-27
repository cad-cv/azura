// clone and clone3 argument decoding. CLONE_INTO_CGROUP exists for clone3 only.
// Partial sharing returns EINVAL.
#include <kernel/clone.h>
#include <kernel/ns.h>
#include <kernel/vfs.h>


struct arguments {
    uint64_t flags, pidfd, child_tid, parent_tid, signal, stack, stack_size, tls, set_tid, set_tid_size, cgroup;
};

long clone3_call(struct task *t, uint64_t *a)
{
    struct space *s = &t->proc->mm->space;
    struct arguments in = {0};
    size_t size = a[1];
    if (size > PAGE_SIZE)
        return -E2BIG;
    if (size < 64)
        return -EINVAL;
    if (copy_from_user(s, &in, a[0], size < sizeof in ? size : sizeof in))
        return -EFAULT;
    // A longer structure is fine while the kernel would ignore nothing in it.
    for (size_t i = sizeof in; i < size; i++) {
        char c;
        if (copy_from_user(s, &c, a[0] + i, 1))
            return -EFAULT;
        if (c)
            return -E2BIG;
    }
    if ((in.flags & (0xff | CLONE_DETACHED)) || in.signal > 64 || !in.stack != !in.stack_size ||
        !in.set_tid != !in.set_tid_size || ((in.flags & CLONE_PARENT) && in.signal) || in.set_tid_size > 32)
        return -EINVAL;
    if (in.stack && (in.stack >= USER_TOP || in.stack_size > USER_TOP - in.stack))
        return -EINVAL;
    struct clone c = {.flags = in.flags,
                      .stack = in.stack + in.stack_size,
                      .tls = in.tls,
                      .parent_tid = in.parent_tid,
                      .child_tid = in.child_tid,
                      .pidfd = in.pidfd,
                      .signal = in.signal,
                      .cgroup = in.cgroup};
    if (in.set_tid_size) {
        // The innermost number comes first, the last may be the global one.
        struct pidns *ns = (struct pidns *)t->ns->of[NS_PID];
        unsigned level = ns->level + !!(in.flags & CLONE_NEWPID);
        if (in.set_tid_size > level + 1 || in.set_tid_size > PID_LEVELS)
            return -EINVAL;
        if (copy_from_user(s, c.set_tid, in.set_tid, in.set_tid_size * sizeof(int)))
            return -EFAULT;
        c.set_count = in.set_tid_size;
        for (unsigned i = 0; i < c.set_count; i++)
            if (c.set_tid[i] <= 0)
                return -EINVAL;
        if (!own_capable(t, CAP_SYS_ADMIN))
            return -EPERM;
        if (c.set_count == level + 1) {
            if (!capable(t, CAP_SYS_ADMIN))
                return -EPERM;
            c.tid = c.set_tid[level];
        }
    }
    return clone_task(t, &c);
}

// clone returns a pidfd through the parent TID pointer. arm64 passes TLS before
// the child TID pointer.
long task_clone(struct task *t, uint64_t *a)
{
    unsigned flags = a[0];
    if ((flags & CLONE_PIDFD) && (flags & (CLONE_PARENT_SETTID | CLONE_DETACHED)))
        return -EINVAL;
    struct clone c = {.flags = flags & ~0xffu & ~CLONE_DETACHED, .stack = a[1], .tls = a[3], .parent_tid = a[2],
                      .child_tid = a[4], .pidfd = a[2], .signal = flags & 0xff};
    return clone_task(t, &c);
}
