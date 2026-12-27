// The disk mutex protects VFS references and ext4 scratch storage across
// EL1 sleeps. Check contention before lookup, fd installation or mutation.
#include <kernel/sysno.h>
#include <kernel/disk.h>

bool disk_protected(struct task *t)
{
    // Group death must not retire a live kernel continuation.
    return disk_owner && t->proc == disk_owner->proc;
}

bool disk_serialized(struct task *t)
{
    uint64_t *a = t->saved->x;
    switch (a[8]) {
    case SYS_sendfile:
    case SYS_splice:
    case SYS_tee:
    case SYS_copy_file_range:
    case SYS_readahead: // Stages through a shared page, whatever the files are.
        return true;
    case SYS_read ... SYS_pwritev: case SYS_preadv2: case SYS_pwritev2: {
        struct file *f = getfile(t, a[0]);
        if (!f || !f->entry)
            return false;
        struct inode *n = f->entry->node;
        return n->device == VDA || (n->sb && (n->sb->kind == EXT4 || synthetic(n)));
    }
    case SYS_exit: case SYS_exit_group: case SYS_rt_sigreturn:
        return disk_protected(t);
    case SYS_shmat: // Only SHM_REMAP replaces mappings.
        if (!(a[2] & 040000))
            return false;
        // Fall through.
    case SYS_munmap: case SYS_mremap: case SYS_shmdt: {
        // Dropping the last reference to a file frees names that the holder
        // may be using. A plain read or write holds none across its waits.
        if (!disk_owner)
            return false;
        unsigned nr = disk_owner->saved->x[8];
        return nr < SYS_read || nr > SYS_pwrite64;
    }
    case SYS_mmap:
        // Only a fixed mapping can replace another one, and mapping a file may
        // save its access time.
        if (!disk_owner)
            return false;
        return !(a[3] & 0x20) ||
               ((a[3] & 0x100010) && (disk_owner->saved->x[8] < SYS_read || disk_owner->saved->x[8] > SYS_pwrite64));
    case SYS_setxattr ... SYS_getcwd:
    case SYS_dup ... SYS_inotify_rm_watch:
    case SYS_ioctl:
    case SYS_flock ... SYS_close:
    case SYS_pipe2:
    case SYS_getdents64:
    case SYS_lseek:
    case SYS_readlinkat ... SYS_fdatasync:
    case SYS_utimensat:
    case SYS_umask:
    case SYS_io_uring_setup: case SYS_io_uring_enter: case SYS_io_uring_register:
    case SYS_socket ... SYS_recvmsg:
    case SYS_signalfd4:
    case SYS_timerfd_create:
    case SYS_clone:
    case SYS_execve:
    case SYS_swapon:
    case SYS_swapoff:
    case SYS_msync:
    case SYS_execveat:
    case SYS_accept4:
    case SYS_recvmmsg:
    case SYS_sendmmsg:
    case SYS_close_range:
    case SYS_syncfs:
    case SYS_renameat2:
    case SYS_statx:
    case SYS_clone3:
    case SYS_pidfd_getfd:
    case SYS_faccessat2:
    case SYS_fchmodat2: return true;
    default:
        return false;
    }
}
