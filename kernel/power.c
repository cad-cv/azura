// reboot_call starts shutdown. power_poll runs between scheduler passes,
// leaving IRQs and normal signal delivery available through the grace period.
#include <kernel/boot.h>
#include <kernel/disk.h>
#include <kernel/driver.h>
#include <kernel/signal.h>
#include <kernel/smp.h>

struct process *power_caller;
bool power_finalizing;
static bool reset, killing;
static uint64_t start, deadline;
#define BUTTON_NS 5000000000UL // services may take longer to end than one program that calls reboot

static unsigned targets(int sig)
{
    unsigned count = 0;
    for (unsigned i = 1; i < task_end; i++) {
        struct task *t = processes[i];
        if (!t || t != t->proc->head || !t->proc->refs || t->proc == power_caller)
            continue;
        if (sig)
            signal_send(t, (struct siginfo){.signo = sig, .code = 128});
        count++;
    }
    return count;
}

long reboot_call(struct task *t, uint64_t *a)
{
    unsigned magic = a[1], cmd = a[2];
    if ((unsigned)a[0] != 0xfee1dead ||
        (magic != 672274793 && magic != 85072278 &&
         magic != 369367448 && magic != 537993216))
        return -EINVAL;
    switch (cmd) {
    case 0x89abcdef: case 0: // CAD_ON, CAD_OFF
        return 0;
    case 0x4321fedc: case 0xcdef0123: case 0x01234567:
        break;
    default:
        return -EINVAL;
    }
    if (power_caller)
        return -EBUSY;
    reset = cmd == 0x01234567;
    power_caller = t->proc;
    start = monotonic_ns();
    deadline = start + 1000000000;
    t->state = WAITING;
    klog(KERN_INFO, "shutdown SIGTERM count=%u", targets(15));
    return 0;
}

static bool pressed;

// Signals need the kernel lock, so this waits for drivers_work.
void power_button(void)
{
    pressed = true;
    drivers_pending = true;
}

// As if PID 1 had asked for it, which gives everyone else time to end.
void power_work(void)
{
    struct task *init = processes[0];
    if (!pressed || power_caller || !init || !init->proc)
        return;
    pressed = false;
    klog(KERN_INFO, "power button");
    reset = false;
    power_caller = init->proc;
    start = monotonic_ns();
    deadline = start + BUTTON_NS;
    klog(KERN_INFO, "shutdown SIGTERM count=%u", targets(15));
}

static _Noreturn void finish(void)
{
    klog(KERN_INFO, "shutdown " POWER_NAME " %s elapsed=%lu us", reset ? "SYSTEM_RESET" : "SYSTEM_OFF",
         (monotonic_ns() - start) / 1000);
    nvme_stop();
    system_power(reset);
}

void power_timeout(void)
{
    if (monotonic_ns() >= deadline) {
        klog(KERN_ERR, "shutdown sync timeout");
        finish();
    }
}

// Init and the caller stay frozen and never exit. Drop their files and
// programs too, since either may hold the last reference to a deleted inode.
static void release_held(void)
{
    for (unsigned i = 0; i < task_end; i++) {
        struct task *t = processes[i];
        if (!t || t != t->proc->head || !t->proc->refs || !power_held(t))
            continue;
        for (unsigned j = 0; j < task_end; j++)
            if (processes[j] && processes[j]->proc == t->proc && processes[j]->cpu)
                evict(processes[j]);
        files_close(t, false);
        drop_image(t);
    }
}

void power_poll(void)
{
    unsigned left = targets(0);
    if (left || disk_owner) {
        if (monotonic_ns() < deadline)
            return;
        if (!killing) {
            killing = true;
            deadline = monotonic_ns() + 200000000;
            klog(KERN_INFO, "shutdown SIGKILL count=%u", targets(9));
            return;
        }
        klog(KERN_WARN, "shutdown timeout remaining=%u", left);
    }
    reap_zombies();
    if (disk_owner) {
        klog(KERN_ERR, "shutdown sync skipped: stuck disk transaction");
        finish();
    }
    power_finalizing = true;
    deadline = monotonic_ns() + 3000000000UL;
    klog(KERN_INFO, "shutdown reaped, sync and flush");
    release_held();
    ext_reap();
    // ext_remount flushes data before updating and flushing the clean bit.
    int err = disk_mounted() && ext_writable && !ext_orphans
        ? ext_remount(true) : cache_sync(NULL);
    if (!err && ext_orphans)
        err = -EBUSY;
    if (err)
        klog(KERN_ERR, "shutdown sync failed error=%d", err);
    finish();
}
