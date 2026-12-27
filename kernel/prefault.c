// fault_prepare loads cold pages of user buffers before system calls that
// cannot start over once they have consumed or stored something. Every other
// call can fail its copy and be replayed by run_syscall. fault_park loads pages
// in place, pages_ready before a signal is delivered.
#include <kernel/sysno.h>
#include <kernel/disk.h>
#include <kernel/smp.h>
#include <kernel/unix.h>
#include <kernel/swap.h>
#include <arch/abi.h>

// Longer transfers continue after a second look, but never pin the whole cache.
#define WINDOW (CACHE_SLOTS / 4 * PAGE_SIZE)
#define TIGHT 1024 // free pages below which anonymous memory may run out

// 0, or FAULT_BLOCKED once t waits for one of the pages, the call then returns
// REPLAY. A bad address is left for the call to report. need is 1 to read and
// 2 to write. Drivers use this for buffers named inside ioctl arguments.
int user_ready(struct task *t, uintptr_t va, size_t len, unsigned need)
{
    struct space *s = &t->proc->mm->space;
    if (!va || !len || va >= USER_TOP || len > USER_TOP - va)
        return 0;
    if (len > WINDOW)
        len = WINDOW;
    bool tight = !pages_plenty(TIGHT);
    for (uintptr_t end = va + len; va < end;) {
        if (!(user_allows(s, va) & need)) {
            struct region *r = region_find(s->root, va);
            if (r && !(r->file && r->file->node->ext) && !tight && !r->uffd) {
                if (!swap_active) {
                    va = r->end; // filled during the copy
                    continue;
                }
                if (!(user_allows(s, va) & 64)) {
                    va = (va | (PAGE_SIZE - 1)) + 1;
                    continue;
                }
            }
            int err = fault_resolve(t, va, need);
            if (err)
                return err == FAULT_BLOCKED ? err : 0;
        }
        va = (va | (PAGE_SIZE - 1)) + 1;
    }
    return 0;
}

// The buffer of a scalar transfer, and the part where a long one goes on.
static int linear(struct task *t, uintptr_t va, size_t len, unsigned need)
{
    int err = user_ready(t, va, len, need);
    if (err || len <= WINDOW || t->progress >= len || !t->progress)
        return err;
    return user_ready(t, va + t->progress, len - t->progress, need);
}

static int vectors_from(struct task *t, uintptr_t va, size_t count, unsigned need, size_t skip)
{
    struct vector v;
    if (count > 1024)
        return 0;
    int err = user_ready(t, va, count * sizeof v, 1);
    size_t left = WINDOW;
    for (size_t i = 0; !err && left && i < count; i++) {
        if (copy_from_user(&t->proc->mm->space, &v, va + i * sizeof v, sizeof v))
            break;
        size_t pass = skip < v.len ? skip : v.len;
        skip -= pass;
        size_t len = v.len - pass < left ? v.len - pass : left;
        err = user_ready(t, v.base + pass, len, need);
        left -= len;
    }
    return err;
}

static int vectors(struct task *t, uintptr_t va, size_t count, unsigned need)
{
    int err = vectors_from(t, va, count, need, 0);
    return err || t->progress < PAGE_SIZE ? err : vectors_from(t, va, count, need, t->progress);
}

static int message(struct task *t, uintptr_t va, unsigned need)
{
    struct msg h;
    int err = user_ready(t, va, sizeof h, need);
    if (err || copy_from_user(&t->proc->mm->space, &h, va, sizeof h))
        return err;
    err = user_ready(t, h.name, h.namelen < 128 ? h.namelen : 128, need);
    if (!err)
        err = user_ready(t, h.control, h.space, need);
    return err ? err : vectors(t, h.iov, h.count, need);
}

static int batch(struct task *t, uintptr_t va, unsigned count, unsigned need)
{
    int err = 0;
    for (unsigned i = t->batch; !err && i < count && i < 1024; i++) {
        err = user_ready(t, va + 64UL * i, 64, 2);
        if (!err)
            err = message(t, va + 64UL * i, need);
    }
    return err;
}

static int buffers(struct task *t, uint64_t *a)
{
    int err = 0;
    unsigned nr = a[8];
    switch (nr) {
    case SYS_epoll_pwait: case SYS_epoll_pwait2: return user_ready(t, a[1], (size_t)(int)a[2] * EPOLL_EVENT, 2);
    case SYS_ioctl: // the command number tells the size and direction of its argument
        return user_ready(t, a[2], a[1] >> 16 & 0x3fff, a[1] >> 31 & 1 ? 2 : 1);
    case SYS_getdents64: return user_ready(t, a[1], a[2], 2);
    case SYS_read: case SYS_pread64: return linear(t, a[1], a[2], 2);
    case SYS_write: case SYS_pwrite64: return linear(t, a[1], a[2], 1);
    case SYS_readv: case SYS_preadv: case SYS_preadv2: return vectors(t, a[1], a[2], 2);
    case SYS_writev: case SYS_pwritev: case SYS_pwritev2: return vectors(t, a[1], a[2], 1);
    case SYS_sendfile: return user_ready(t, a[2], 8, 2);
    case SYS_vmsplice: { // the end of the pipe decides the direction
        struct file *f = getfile(t, a[0]);
        return vectors(t, a[1], a[2], f && !(f->flags & 3) ? 2 : 1);
    }
    case SYS_splice: case SYS_copy_file_range:
        err = user_ready(t, a[1], 8, 2);
        return err ? err : user_ready(t, a[3], 8, 2);
    case SYS_exit: case SYS_exit_group: return futex_prepare(t, nr == SYS_exit_group);
    case SYS_nanosleep: return user_ready(t, a[1], 16, 2);
    case SYS_clock_nanosleep: return a[1] ? 0 : user_ready(t, a[3], 16, 2);
    case SYS_rt_sigtimedwait: return user_ready(t, a[1], 128, 2);
    case SYS_accept: case SYS_accept4:
        err = a[1] ? user_ready(t, a[1], 128, 2) : 0;
        return err ? err : user_ready(t, a[2], 4, 2);
    case SYS_sendto: return user_ready(t, a[1], a[2], 1);
    case SYS_recvfrom:
        err = linear(t, a[1], a[2], 2);
        if (!err && a[4])
            err = user_ready(t, a[4], 128, 2);
        return err ? err : user_ready(t, a[5], 4, 2);
    case SYS_getsockopt: { // SO_ERROR clears what it reports
        unsigned len;
        err = user_ready(t, a[4], 4, 2);
        if (err || copy_from_user(&t->proc->mm->space, &len, a[4], 4))
            return err;
        return user_ready(t, a[3], len < PAGE_SIZE ? len : PAGE_SIZE, 2);
    }
    case SYS_sendmsg: return message(t, a[1], 1);
    case SYS_recvmsg: return message(t, a[1], 2);
    case SYS_clone:
        if (!(a[0] & 0x100) && !swap_ready(t))
            return FAULT_BLOCKED;
        if (a[0] & 0x101000) // PARENT_SETTID and PIDFD
            err = user_ready(t, a[2], 4, 2);
        return !err && (a[0] & 0x1000000) ? user_ready(t, a[4], 4, 2) : err;
    case SYS_recvmmsg:
        err = user_ready(t, a[4], 16, 2);
        return err ? err : batch(t, a[1], a[2], 2);
    case SYS_sendmmsg: return batch(t, a[1], a[2], 1);
    case SYS_clone3: { // flags, pidfd, child_tid, parent_tid
        uint64_t in[4];
        err = user_ready(t, a[0], sizeof in, 1);
        if (err || copy_from_user(&t->proc->mm->space, in, a[0], sizeof in))
            return err;
        if (!(in[0] & 0x100) && !swap_ready(t))
            return FAULT_BLOCKED;
        if (in[0] & 0x1000)
            err = user_ready(t, in[1], 4, 2);
        if (!err && (in[0] & 0x1000000))
            err = user_ready(t, in[2], 4, 2);
        return !err && (in[0] & 0x100000) ? user_ready(t, in[3], 4, 2) : err;
    }
    default: return 0;
    }
}

// False if t waits. Its call has not begun.
static bool fault_prepare(struct task *t)
{
    return !buffers(t, t->saved->x);
}

// A transfer longer than its preparation met a page that is not there after
// done bytes. True if the call should return REPLAY to go on at t->progress.
// Requests of io_uring use fault_park instead.
bool copy_later(struct task *t, size_t done)
{
    if (t != this_cpu()->current || !t->cold || !fault_syscall(t))
        return false;
    t->progress = done;
    return true;
}

static int park(struct task *t, uintptr_t va, size_t len, unsigned need, bool *parked)
{
    struct space *s = &t->proc->mm->space;
    if (!va || va >= USER_TOP || len > USER_TOP - va)
        return -EFAULT;
    if (len > WINDOW)
        len = WINDOW;
    for (uintptr_t end = va + len; va < end; va = (va | (PAGE_SIZE - 1)) + 1)
        for (unsigned tries = 0; !(user_allows(s, va) & need); tries++) {
            int err = space_fault(s, va, need, NULL);
            if (!err)
                continue;
            struct region *r = region_find(s->root, va);
            if (!r)
                return -EFAULT;
            if (tries == 16)
                return -EAGAIN; // a good address, but others keep taking the page
            if (err == FAULT_OOM) {
                if (!region_unpin(256)) {
                    if (!swap_wait(NULL))
                        return -ENOMEM;
                    *parked = true;
                }
                continue;
            }
            if (user_allows(s, va) & 64) {
                *parked = true;
                swap_load(s, va);
                continue;
            }
            if ((err != FAULT_BLOCKED && err != FAULT_DISK) || !r->file)
                return -EFAULT;
            if (tries)
                ext_room();
            *parked = true;
            struct dentry *file = r->file;
            size_t pos = r->offset + ((va & ~(PAGE_SIZE - 1)) - r->start);
            retain(file);
            err = err == FAULT_DISK ? ext_fill(file->node, pos) : ext_load(file->node, pos);
            release(file);
            if (err)
                return -EFAULT;
        }
    return 0;
}

// For calls that hold the disk mutex and io_uring requests: make a buffer of
// t accessible now, parking for the disk if necessary. Another task can drop
// a page while this waits for the next one, so look again.
unsigned fault_parks;
int fault_park(struct task *t, uintptr_t va, size_t len, unsigned need)
{
    bool parked = true;
    int err = 0;
    for (unsigned i = 0; !err && parked && i < 4; i++) {
        parked = false;
        err = park(t, va, len, need, &parked);
        fault_parks += parked;
    }
    if (!err)
        this_cpu()->current->cold = 0;
    return err;
}

// A system call that failed only for lack of a user page starts over. Undo
// what the dispatcher itself changed, the call has cleaned up after itself.
void run_syscall(struct task *t, struct frame *f)
{
    uint64_t first = f->x[0], pc = f->pc, deadline = t->deadline;
    uint64_t mask = t->sigmask, oldmask = t->oldmask;
    size_t progress = t->progress;
    unsigned batch = t->batch;
    bool temporary = t->temporary;
    t->cold = 0;
    if (fault_prepare(t)) {
        t->cold = 0;
        syscall(t, f);
        // An exec or exit may have replaced the task and its frame.
        if (this_cpu()->current != t || t->saved != f)
            return;
        if ((long)f->x[0] != REPLAY) {
            if (!t->cold || t->state != RUNNING || f->pc != pc || (long)f->x[0] >= 0 || (long)f->x[0] < -4095)
                return;
            if (!fault_syscall(t))
                return;
            t->progress = progress;
            t->batch = batch;
            t->deadline = deadline;
            t->sigmask = mask;
            t->oldmask = oldmask;
            t->temporary = temporary;
        }
        f->x[0] = first;
    }
    f->pc = pc - CALL_SIZE;
    t->sleeping = PAGING;
}

// Bring in the pages that signal delivery writes to, before the signal leaves
// the queue. False if t has to wait for one. A bad address is found out later.
bool pages_ready(struct task *t, uintptr_t va, size_t len)
{
    for (uintptr_t end = va + len; va && va < end; va = (va | (PAGE_SIZE - 1)) + 1)
        while (!(user_allows(&t->proc->mm->space, va) & 2)) {
            // Waiting for a page of an instruction that will fault again.
            if (t->state == WAITING) {
                cancel_wait(t);
                task_ready(t);
            }
            int err = fault_resolve(t, va, 2);
            if (err == FAULT_BLOCKED)
                return false;
            if (err)
                return true;
        }
    return true;
}
