// Linux system calls in the generic numbering, which arm64 uses as it is.
// Dispatch x8 with x0..x5 as arguments.
// Process calls may suspend the caller or replace its saved frame.
#include "stash.h"
#include <kernel/sysno.h>
#include <kernel/notify.h>
#include <kernel/uring.h>
#include <kernel/unix.h>
#include <kernel/disk.h>
#include <kernel/boot.h>
#include <kernel/tty.h>
#include <kernel/signal.h>
#include <kernel/smp.h>
#include <kernel/timer.h>
#include <kernel/ns.h>
#include <kernel/swap.h>
#include <kernel/uffd.h>

void syscall(struct task *t, struct frame *f)
{
    // A rewound SVC stays identifiable through wakeup and preemption.
    // All user copies below walk the current page tables again.
    t->sleeping = NONE;
    t->bad_buffer = false;
    uint64_t *a = f->x;
    // A last reference may have disappeared in exit or signal teardown.
    if (!disk_owner && (ext_orphans || ext_crowded) && disk_serialized(t)) {
        if (ext_crowded)
            ext_forget();
        ext_reap();
    }
    switch (a[8]) {
    case SYS_futex: a[0] = futex_call(t, a); return;
    case SYS_set_robust_list:
        if (a[1] != 24) { a[0] = -EINVAL; return; }
        t->robust = a[0];
        a[0] = 0;
        return;
    case SYS_get_robust_list: {
        struct task *target = a[0] ? find_task(t, a[0]) : t;
        long size = 24;
        a[0] = !target ? -ESRCH : copy_to_user(&t->proc->mm->space, a[2], &size, 8) ||
            copy_to_user(&t->proc->mm->space, a[1], &target->robust, 8) ? -EFAULT : 0;
        return;
    }
    case SYS_syslog: a[0] = log_call(t, a); return;
    case SYS_getrusage: { // getrusage: timeval pairs followed by fourteen counters
        int who = a[0];
        if (who < -1 || who > 1) {
            a[0] = -EINVAL;
            return;
        }
        struct process *p = t->proc;
        uint64_t u = who < 0 ? p->children_user : who ? t->user_ns : p->user_ns;
        uint64_t k = who < 0 ? p->children_system : who ? t->system_ns : p->system_ns;
        long usage[18] = {u / 1000000000, u / 1000 % 1000000,
                          k / 1000000000, k / 1000 % 1000000};
        a[0] = copy_to_user(&t->proc->mm->space, a[1], usage, sizeof usage);
        return;
    }
    case SYS_capget: a[0] = capget(t, a[0], a[1]); return;
    case SYS_capset: a[0] = capset(t, a[0], a[1]); return;
    case SYS_io_uring_setup: a[0] = uring_setup(t, a); return;
    case SYS_io_uring_register: a[0] = uring_register(t, a); return;
    case SYS_io_uring_enter: {
        long result = uring_enter(t, a);
        if (t->state == WAITING || result == PENDING) { // wait, or yield the lock
            t->sleeping = POLLING;
            f->pc -= CALL_SIZE;
        } else {
            signal_unmask(t);
            t->progress = t->deadline = 0;
            a[0] = result;
        }
        return;
    }
    case SYS_prctl:
        if (cred_prctl(t, a))
            return;
        if (a[0] == 16) { // PR_GET_NAME
            a[0] = copy_to_user(&t->proc->mm->space, a[1], t->comm, sizeof t->comm);
        } else if (a[0] == 15) { // PR_SET_NAME
            char name[16] = {0};
            for (unsigned i = 0; i < sizeof name - 1; i++) {
                if (copy_from_user(&t->proc->mm->space, name + i, a[1] + i, 1)) {
                    a[0] = -EFAULT;
                    return;
                }
                if (!name[i])
                    break;
            }
            memcpy(t->comm, name, sizeof name);
            a[0] = 0;
        } else if (a[0] == 35) { // PR_SET_MM, no address can be changed
            a[0] = a[4] || (a[3] && a[1] != 12 && a[1] != 14) || capable(t, CAP_SYS_RESOURCE) ? -EINVAL : -EPERM;
        } else if (a[0] == 0x53564d41) {
            a[0] = area_prctl(t, a);
        } else if (a[0] == 65 || a[0] == 66) {
            a[0] = mdwe_prctl(t->proc->mm, a);
        } else if (a[0] == 21 || a[0] == 22) { // seccomp
            a[0] = seccomp_prctl(t, a);
        } else {
            log_probe(SYS_prctl, "prctl", a[0]);
            a[0] = -EINVAL; // as Linux answers unknown options
        }
        return;
    case SYS_setregid ... SYS_setfsgid: case SYS_getgroups: case SYS_setgroups:
        a[0] = credentials(t, a);
        return;
    case SYS_setpgid: case SYS_getpgid: case SYS_getsid: case SYS_setsid:
        a[0] = session_call(t, a[8], a[0], a[1]);
        return;
    case SYS_getppid: a[0] = pid_out(t, t->proc->ppid); return;
    case SYS_reboot: a[0] = capable(t, CAP_SYS_BOOT) ? reboot_call(t, a) : -EPERM; return;
    case SYS_clone: a[0] = power_caller ? -EAGAIN : task_clone(t, a); return;
    case SYS_memfd_create: a[0] = memfd_call(t, a[0], a[1]); return;
    case SYS_execve: case SYS_execveat: a[0] = task_exec(t, f); return;
    case SYS_clone3: a[0] = power_caller ? -EAGAIN : clone3_call(t, a); return;
    case SYS_ptrace: a[0] = ptrace_call(t, a); return;
    case SYS_process_vm_readv: case SYS_process_vm_writev: a[0] = vm_transfer(t, a); return;
    case SYS_seccomp: a[0] = seccomp_call(t, a[0], a[1], a[2]); return;
    case SYS_pidfd_send_signal: case SYS_pidfd_open: case SYS_pidfd_getfd: a[0] = pidfd_call(t, a); return;
    case SYS_restart_syscall: a[0] = trace_resume_call(t, a); return;
    case SYS_personality: { // personality, address space randomization never happens anyway
        unsigned old = t->proc->personality;
        if ((unsigned)a[0] != 0xffffffff)
            t->proc->personality = a[0];
        a[0] = old;
        return;
    }
    case SYS_waitid: case SYS_wait4: {
        long result = a[8] == SYS_waitid ? waitid_call(t, f) : task_wait(t, f);
        if (t->state != WAITING)
            a[0] = result;
        return;
    }
    case SYS_getcwd:
    case SYS_mknodat:
    case SYS_mkdirat:
    case SYS_unlinkat:
    case SYS_symlinkat:
    case SYS_linkat:
    case SYS_renameat:
    case SYS_umount2:
    case SYS_mount:
    case SYS_pivot_root:
    case SYS_chdir:
    case SYS_fchdir:
    case SYS_chroot:
    case SYS_readlinkat:
    case SYS_umask:
    case SYS_renameat2: a[0] = namespace_call(t, a); return;
    case SYS_setxattr ... SYS_fremovexattr:
    case SYS_statfs:
    case SYS_fstatfs:
    case SYS_truncate:
    case SYS_ftruncate:
    case SYS_fallocate:
    case SYS_faccessat:
    case SYS_fchmod:
    case SYS_fchmodat:
    case SYS_fchownat:
    case SYS_fchown:
    case SYS_newfstatat: case SYS_fstat: case SYS_utimensat: case SYS_statx: case SYS_faccessat2: case SYS_fchmodat2:
        a[0] = metadata_call(t, a);
        return;
    case SYS_ioctl: { // An ioctl may wait, for example for a page flip.
        uint64_t arg = a[0];
        long result = metadata_call(t, a);
        if (result == REPLAY) { // t waits for a page already
            a[0] = result;
        } else if (t->state == WAITING) {
            t->sleeping = RETRY;
            f->pad = arg;
            f->pc -= CALL_SIZE;
        } else {
            a[0] = result;
            t->progress = t->deadline = 0;
        }
        return;
    }
    case SYS_readahead: case SYS_fadvise64: a[0] = files_call(t, a); return;
    case SYS_eventfd2: a[0] = event_create(t, a[0], a[1]); return;
    case SYS_inotify_init1: case SYS_inotify_add_watch: case SYS_inotify_rm_watch: a[0] = notify_call(t, a); return;
    case SYS_close_range:
    case SYS_socket ... SYS_recvmsg: case SYS_accept4: case SYS_recvmmsg: case SYS_sendmmsg:
    case SYS_flock:
    case SYS_dup:
    case SYS_dup3:
    case SYS_fcntl:
    case SYS_openat:
    case SYS_close:
    case SYS_pipe2:
    case SYS_getdents64:
    case SYS_lseek:
    case SYS_read:
    case SYS_write:
    case SYS_readv:
    case SYS_writev:
    case SYS_pread64:
    case SYS_pwrite64:
    case SYS_preadv:
    case SYS_pwritev:
    case SYS_sendfile:
    case SYS_sync:
    case SYS_fsync:
    case SYS_fdatasync:
    case SYS_msync:
    case SYS_syncfs:
    case SYS_vmsplice: case SYS_splice: case SYS_tee: case SYS_copy_file_range: case SYS_preadv2: case SYS_pwritev2: {
        uint64_t arg = a[0];
        long result = a[8] == SYS_msync                                                   ? vm_call(t, a)
                      : (a[8] >= SYS_socket && a[8] < SYS_syncfs) || a[8] == SYS_sendmmsg ? unix_call(t, a)
                                                                                          : files_call(t, a);
        // A cold disk transfer may have resumed in EL1 with a pending
        // signal before committing any bytes. Let signal_return decide
        // whether to restart just as for a replayable wait.
        if (result == -EINTR && ((a[8] >= SYS_read && a[8] <= SYS_tee) || a[8] >= SYS_copy_file_range) &&
            disk_interrupted(t))
            t->sleeping = RETRY;
        if (result == REPLAY) { // resumes at the progress it saved
            a[0] = result;
            return;
        }
        if (t->state == WAITING) {
            t->sleeping = a[8] == SYS_openat ? FIFO_OPEN : RETRY;
            f->pad = arg;
        }
        if (t->sleeping == RETRY)
            f->pc -= CALL_SIZE;
        else {
            a[0] = result;
            t->progress = t->deadline = 0;
        }
        return;
    }
    case SYS_epoll_create1: case SYS_epoll_ctl:
        a[0] = epoll_control(t, a);
        return;
    case SYS_epoll_pwait: case SYS_epoll_pwait2: case SYS_pselect6: case SYS_ppoll: {
        long result = poll_call(t, a);
        if (t->state == WAITING) {
            t->sleeping = POLLING;
            f->pc -= CALL_SIZE;
        } else {
            signal_unmask(t);
            t->deadline = 0;
            a[0] = result;
        }
        return;
    }
#ifdef CONFIG_KTEST
    case 10005: a[0] = heap_usage(); return;
    case 10003:
        a[0] = 0;
        for (unsigned i = 0; i < task_end; i++)
            a[0] += processes[i] != NULL;
        return;
    case 10002: a[0] = (uintptr_t)f - (uintptr_t)direct(t->stack); return;
    case 10000: stash_empty(); a[0] = free_page_count(); return;
    case 10004: // Includes unqueued timer waits.
    case 10001: // Guest teardown tests synchronize with actual enqueue.
        for (unsigned i = 0; i < task_end; i++)
            if (processes[i] && processes[i]->tid == a[0]) {
                a[0] = a[8] == 10004 ? processes[i]->state == WAITING : !!processes[i]->queue;
                return;
            }
        a[0] = -ESRCH;
        return;
#endif
    case SYS_nanosleep: case SYS_clock_gettime: case SYS_clock_getres: case SYS_clock_nanosleep:
        a[0] = time_call(t, a);
        if (t->wake) {
            t->sleeping = DELAY;
            t->deadline = 0; // see remainder_ready
        }
        return;
    case SYS_sched_yield:
        sched_yield_call(t);
        a[0] = 0;
        return;
    case SYS_sched_setparam ... SYS_sched_getparam:
    case SYS_sched_get_priority_max:
    case SYS_sched_get_priority_min:
    case SYS_sched_rr_get_interval:
    case SYS_sched_setattr:
    case SYS_sched_getattr: a[0] = sched_call(t, a); return;
    case SYS_setpriority: case SYS_getpriority: a[0] = nice_call(t, a); return;
    case SYS_timer_create ... SYS_timer_delete: a[0] = timer_call(t, a); return;
    case SYS_clock_settime: case SYS_gettimeofday: case SYS_settimeofday: a[0] = clock_set_call(t, a); return;
    case SYS_timerfd_create: case SYS_timerfd_settime: case SYS_timerfd_gettime: a[0] = timerfd_call(t, a); return;
    case SYS_signalfd4: a[0] = signalfd_call(t, a); return;
    case SYS_sched_setaffinity: case SYS_sched_getaffinity: case SYS_getcpu: a[0] = affinity_call(t, a); return;
    case SYS_sysinfo: a[0] = system_info(t, a[0]); return;
    case SYS_uname: case SYS_sethostname: case SYS_setdomainname: a[0] = uts_call(t, a); return;
    case SYS_membarrier: // membarrier for musl dlopen. Entry and exit synchronize each CPU.
        if (a[1])
            a[0] = -EINVAL;
        else if (!a[0])
            a[0] = 8 | 16; // PRIVATE_EXPEDITED and REGISTER_PRIVATE_EXPEDITED
        else if (a[0] == 16) {
            t->proc->mm->private_barrier = true;
            a[0] = 0;
        } else if (a[0] == 8) {
            cpu_quiesce(t->proc->mm->space.root);
            sync_cpus();
            a[0] = t->proc->mm->private_barrier ? 0 : -EPERM;
        } else
            a[0] = -EINVAL;
        return;
    case SYS_getrandom:
        a[0] = random_read(&t->proc->mm->space, a[0], a[1], a[2]);
        return;
    case SYS_getrlimit: case SYS_setrlimit: case SYS_prlimit64: a[0] = limit_call(t, a); return;
    case SYS_gettid: a[0] = pid_out(t, t->tid); return;
    case SYS_unshare: a[0] = unshare_call(t, a); return;
    case SYS_setns: a[0] = setns_call(t, a); return;
    case SYS_getpid:
        a[0] = pid_out(t, t->proc->pid);
        return;
    case SYS_getuid: a[0] = uid_out(t, t->uid); return;
    case SYS_geteuid: a[0] = uid_out(t, t->euid); return;
    case SYS_getgid: a[0] = gid_out(t, t->gid); return;
    case SYS_getegid: a[0] = gid_out(t, t->egid); return;
    case SYS_getitimer: case SYS_setitimer: case SYS_kill: case SYS_tkill: case SYS_tgkill: case SYS_sigaltstack:
    case SYS_rt_sigsuspend:
    case SYS_rt_sigaction:
    case SYS_rt_sigprocmask:
    case SYS_rt_sigpending:
    case SYS_rt_sigtimedwait:
    case SYS_rt_sigqueueinfo: a[0] = signal_call(t, a); return;
    case SYS_rt_sigreturn:
        sigreturn(t);
        return;
    case SYS_brk: case SYS_munmap: case SYS_mmap: case SYS_mprotect:
        a[0] = vm_call(t, a);
        return;
    case SYS_mremap: a[0] = remap_call(t, a); return;
    case SYS_swapon: case SYS_swapoff: a[0] = swap_call(t, a); return;
    case SYS_userfaultfd: a[0] = uffd_create(t, a[0]); return;
    case SYS_mlock ... SYS_munlockall: case SYS_mlock2: a[0] = lock_memory(t, a); return;
    case SYS_mincore: case SYS_madvise: a[0] = advise_call(t, a); return;
    case SYS_msgget ... SYS_shmdt: a[0] = sysv_call(t, a); return;
    case SYS_set_tid_address:
        t->clear_tid = a[0];
        a[0] = pid_out(t, t->tid);
        return;
    case SYS_exit:
        if (!trace_exit(t, a[0] & 255, false))
            thread_exit(t, a[0] & 255);
        return;
    case SYS_exit_group:
        if (!trace_exit(t, a[0] & 255, true))
            task_exit(t, a[0] & 255);
        return;
    default:
        a[0] = arch_call(t, a);
    }
}
