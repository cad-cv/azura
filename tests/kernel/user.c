// EL0 integration cases. Real user ELFs exercise the entry stack,
// isolation and preemption. Corrupt copies test loader rollback.
#include "ktest.h"
#include "machine.h"
#include "../../kernel/stash.h"
#include <kernel/vfs.h>
#include <kernel/disk.h>

extern const unsigned char probe[], probe_end[], pie[], pie_end[];

static void load(struct task *t, const char *mode, bool dyn)
{
    const char *argv[] = {"probe", mode, NULL}, *env[] = {"E=test", NULL};
    t->image.space.oom = true; // Poison stale state, just like a reused exec stack.
    KASSERT(elf_load(&t->image, dyn ? pie : probe,
                     dyn ? pie_end - pie : probe_end - probe, argv, env));
    KASSERT(!t->image.space.oom);
}

void user_io(void)
{
    static struct task tasks[2] = {0};
    for (unsigned i = 0; i < 2; i++)
        load(&tasks[i], "hello", i);
    KASSERT(tasks[0].image.entry != tasks[1].image.entry);
    KASSERT(run_tasks(tasks, 2));
    for (unsigned i = 0; i < 2; i++)
        KASSERT_EQ(tasks[i].status, 42);
}

void user_faults(void)
{
    static struct task tasks[6] = {0};
    const char *modes[] = {"null", "kernel", "rx", "xn", "bad", "hello"};
    for (unsigned i = 0; i < 6; i++)
        load(&tasks[i], modes[i], false);
    KASSERT(run_tasks(tasks, 6));
    for (unsigned i = 0; i < 4; i++)
        KASSERT_EQ(tasks[i].status, -11);
    KASSERT_EQ(tasks[4].status, 43);
    KASSERT_EQ(tasks[5].status, 42);
}

static struct task workers[3];

static void observe(void)
{
    uint64_t previous[2] = {0};
    for (unsigned round = 0; round < 40; round++) {
        for (unsigned i = 0; i < 2; i++) {
            struct image *im = workers[i].proc->mm;
            uint64_t value;
            // A crowded host can swallow a whole time slice, so allow a few more.
            for (unsigned spare = 20;; spare--) {
                KASSERT_EQ(copy_from_user(&im->space, &value, im->sp - PAGE_SIZE, 8), 0);
                if (value > previous[i] || !spare)
                    break;
                cpu_halt();
            }
            KASSERT(value > previous[i]);
            previous[i] = value;
            if (round == 39)
                KASSERT_EQ(copy_to_user(&im->space, im->sp - PAGE_SIZE + 8, &value, 8), 0);
        }
        cpu_halt();
    }
}

void user_preempt(void)
{
    load(workers, "1", false);
    load(workers + 1, "2", false);
    workers[2].thread = observe;
    KASSERT(run_tasks(workers, 3));
    for (unsigned i = 0; i < 3; i++) {
        KASSERT_EQ(workers[i].status, 0);
        KASSERT(workers[i].ticks >= 40);
    }
}

void user_copy(void)
{
    struct space s = {0};
    uint64_t v = 123, got;
    KASSERT(user_page(&s, PAGE_SIZE, true, false));
    KASSERT_EQ(copy_from_user(&s, &got, 8190, 8), -EFAULT);
    KASSERT(user_page(&s, 8192, true, false));
    KASSERT_EQ(copy_to_user(&s, 8190, &v, 8), 0);
    KASSERT_EQ(copy_from_user(&s, &got, 8190, 8), 0);
    KASSERT_EQ(got, v);
    KASSERT(user_page(&s, 12288, false, true));
    KASSERT_EQ(copy_to_user(&s, 12288, &v, 8), -EFAULT);
    KASSERT_EQ(copy_from_user(&s, &got, KBASE, 8), -EFAULT);
    KASSERT_EQ(copy_to_user(&s, UINTPTR_MAX - 1, &v, 8), -EFAULT);
    KASSERT_EQ(copy_from_user(&s, &got, 0, 8), -EFAULT);
    space_free(&s);

    static struct task t;
    load(&t, "cross_boundary", true);
    KASSERT(run_tasks(&t, 1));
    KASSERT_EQ(t.status, 43);
}

void user_efault(void)
{
    static struct task t;
    load(&t, "efault", false);
    KASSERT(run_tasks(&t, 1));
    KASSERT_EQ(t.status, 43);
}

void elf_bad(void)
{
    size_t len = probe_end - probe;
    unsigned char *buf = kmalloc(len);
    KASSERT(buf);
    struct image im = {0};
    KASSERT(!elf_load(&im, probe, 63, NULL, NULL));
    for (unsigned test = 0; test < 5; test++) {
        for (size_t i = 0; i < len; i++)
            buf[i] = probe[i];
        uint64_t *ph = (void *)(buf + *(uint64_t *)(buf + 32));
        unsigned count = *(uint16_t *)(buf + 56);
        unsigned i = 0;
        while (i < count && (uint32_t)ph[7*i] != 1)
            i++;
        KASSERT(i + 1 < count);
        uint64_t *first = ph + 7*i;
        switch (test) {
        case 0: buf[0] = 0; break;
        case 1:
            for (unsigned j = 0; j < 7; j++)
                ph[7*(count-1) + j] = first[j];
            break;
        case 2: first[5] = UINT64_MAX; break;
        case 3: first[4] = UINT64_MAX; break;
        case 4: first[0] |= 3UL << 32; break;
        }
        KASSERT(!elf_load(&im, buf, len, NULL, NULL));
        KASSERT_EQ(im.space.root, 0);
    }
    kfree(buf);
}

#ifdef MUSL_FILE
void musl_run(void)
{
    vfs_init();
    // A disk root ends read-only, without the memory of an open journal.
    bool reopen = vfs_root->node->ext && ext_writable;
    if (reopen)
        KASSERT(!ext_remount(true));
    // Directories stay in memory once somebody looked into them.
    ext_forget_all();
    if (vfs_root->node->ext)
        cache_drop();
    size_t baseline = free_page_count(), heap = heap_usage(), pages = heap_pages(), objects = heap_objects();
    if (reopen)
        KASSERT(!ext_remount(false));
    static struct task tasks[2];
    tasks[0].root = tasks[0].cwd = vfs_root;
    struct dentry *d;
    KASSERT(!lookup(tasks, CWD, MUSL_FILE, true, &d));
    tasks[0].exe = d;
    unsigned char type;
    KASSERT(!inode_copy(d->node, 16, &type, 1, false));
    const char *argv[] = {"program", "argument", NULL}, *env[] = {"E=test", NULL};
    KASSERT_EQ(type, ELF_TYPE);
    KASSERT(elf_inode(&tasks[0].image, d->node, argv, env));
    unsigned count = 1;
#ifdef TLS_PAIR
    KASSERT(elf_inode(&tasks[1].image, d->node, argv, env));
    count++;
#endif
    void *spans[256];
    unsigned used = 0;
    if (same(MUSL_FILE, "/bin/chunks")) {
        while (used < 256 && (spans[used] = kmalloc(6 << 20)))
            used++;
        for (unsigned i = 0; i < used; i += 2)
            kfree(spans[i]);
        KASSERT(used > 10 && !kmalloc(16 << 20));
    }
    KASSERT(run_tasks(tasks, count));
    for (unsigned i = 1; i < used; i += 2)
        kfree(spans[i]);
    // Directories stay in memory once somebody looked into them.
    ext_forget_all();
    if (vfs_root->node->ext)
        cache_drop();
    // Nodes of a device that came back may sit in another part of the heap,
    // and in blocks that are a bit larger or smaller than the first ones.
    bool replug = !memcmp(MUSL_FILE, "/bin/usb", 8) || !memcmp(MUSL_FILE, "/bin/uas", 8);
    if (replug)
        baseline += pages - heap_pages();
    KASSERT_EQ(heap_objects(), objects);
    stash_empty();
    KASSERT_EQ(free_page_count(), baseline);
    if (!replug)
        KASSERT_EQ(heap_usage(), heap);
    if (fb_base)
        for (size_t i = 0; i < FB_SIZE; i += PAGE_SIZE)
            KASSERT_EQ(page_refs(fb_base + i), 1);
    for (unsigned i = 0; i < MAX_TASKS; i++)
        KASSERT(!processes[i]);
    for (unsigned i = 0; i < count; i++) {
        KASSERT_EQ(tasks[i].status, EXPECTED);
#ifdef TLS_PAIR
        KASSERT(tasks[i].ticks > 0);
#endif
    }
    if (EXPECTED == -11) {
        load(tasks, "hello", false);
        KASSERT(run_tasks(tasks, 1));
        KASSERT_EQ(tasks->status, 42);
    }
}
#endif

void proc_stat(void)
{
    static struct task task;
    for (unsigned i = 0; i < 2; i++) {
        load(&task, "stat", i);
        KASSERT(run_tasks(&task, 1));
        KASSERT_EQ(task.status, 42);
    }
}
