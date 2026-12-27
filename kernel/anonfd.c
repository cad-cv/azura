// Descriptors without an inode or a buffer of their own: timerfd, signalfd.
#include <kernel/sysno.h>
#include <kernel/unix.h>
#include <kernel/anonfd.h>

int anon_install(struct task *t, const struct anon_ops *ops, void *data, unsigned flags)
{
    int fd = install(t, NULL, flags | 2);
    if (fd < 0) {
        kfree(data);
        return fd;
    }
    struct file *f = getfile(t, fd);
    f->ops = ops;
    f->data = data;
    return fd;
}

// One record set per call. The operation fills a kernel buffer, returns the
// size, -EAGAIN to wait on its queue, or another error.
long anon_io(struct task *t, struct file *f, uint64_t *a)
{
    static struct vector vec[1024];
    static char buf[ANON_BUFFER];
    if (a[8] != SYS_read && a[8] != SYS_readv)
        return a[8] == SYS_getdents64                                             ? -ENOTDIR
               : a[8] == SYS_lseek || a[8] == SYS_pread64 || a[8] == SYS_pwrite64 ? -ESPIPE
                                                                                  : -EINVAL;
    struct vector *v = vec;
    size_t count = 1, len = 0;
    vec[0] = (struct vector){a[1], a[2]};
    if (a[8] == SYS_readv) {
        count = a[2];
        if (count > 1024)
            return -EINVAL;
        if (stable_from_user(t, v, a[1], count * sizeof *v))
            return -EFAULT;
    }
    for (size_t i = 0; i < count; i++) {
        if (v[i].len > INT64_MAX - len)
            return -EINVAL;
        len += v[i].len;
    }
    struct wait_queue *queue;
    long n = f->ops->read(t, f, buf, len < sizeof buf ? len : sizeof buf, &queue);
    if (n == -EAGAIN && !(f->flags & NONBLOCK)) {
        sleep_on(t, queue, 0);
        return 0;
    }
    for (long done = 0; done < n; v++) {
        size_t part = v->len < (size_t)(n - done) ? v->len : (size_t)(n - done);
        if (part && copy_to_user(&t->proc->mm->space, v->base, buf + done, part))
            return -EFAULT;
        done += part;
    }
    return n;
}
