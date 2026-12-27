// Checked transfers between EL1 and EL0 memory through the direct map:
// copy_from_user, copy_to_user, string_from_user and user_cas. Missing pages
// are filled in here. One that needs the disk or a victim fails the copy and
// is noted in task.cold, the system call then starts over. The space can be
// that of another process, for a debugger.
#include <kernel/vfs.h>
#include <kernel/smp.h>
#include <kernel/fast.h>
#include "tables.h"

// A failed copy is worth another try once this page could be loaded.
static void missing(struct space *s, uintptr_t va, unsigned need, int err)
{
    struct task *t = this_cpu()->current;
    if (err != FAULT_ACCESS && err != FAULT_MAP && err != FAULT_BUS && t && t->proc && space_live(s->root)) {
        t->cold = va;
        t->coldroot = s->root;
        t->coldneed = need;
    }
}

bool copy_cold(void)
{
    struct task *t = this_cpu()->current;
    return t && t->cold;
}

// Fill a leaf that may permit nothing, for a debugger.
uint64_t *user_force(struct space *s, uintptr_t va)
{
    int err = user_allows(s, va) & 8 ? 0 : space_fault(s, va, 0, NULL);
    if (err)
        missing(s, va, 0, err);
    return err ? NULL : walk(s, va, false);
}

// The leaf, once it permits the access.
static uint64_t resident(struct space *s, uintptr_t va, bool write)
{
    uint64_t e = peek(s, va);
    if ((e & 1) && (e & USER) && !(write && pte_sealed(e))) {
        if (!(e & AF))
            user_touch(s, va);
        return e;
    }
    int err = space_fault(s, va, write ? 2 : 1, NULL);
    if (!err)
        return peek(s, va);
    missing(s, va, write ? 2 : 1, err);
    return 0;
}

// Use only trusted direct aliases. No speculative dereference of a user VA.
static int transfer(struct space *s, uintptr_t va, unsigned char *buf,
                    size_t len, bool write)
{
    if (va >= USER_TOP || len > USER_TOP - va)
        return -EFAULT;
    while (len) {
        uint64_t slot = resident(s, va, write);
        if (!slot)
            return -EFAULT;
        size_t off = va % PAGE_SIZE, n = PAGE_SIZE - off;
        if (n > len)
            n = len;
        unsigned char *p = direct((slot & ADDR) + off);
        if (len == 4 && va % 4 == 0) {
            // Futex words race with EL0 on other CPUs. Never tear them, and
            // order clear_child_tid after the dead thread's last stores.
            unsigned word;
            if (write) {
                memcpy(&word, buf, 4);
                __atomic_store_n((unsigned *)p, word, __ATOMIC_RELEASE);
            } else {
                word = __atomic_load_n((unsigned *)p, __ATOMIC_ACQUIRE);
                memcpy(buf, &word, 4);
            }
            return 0;
        }
        if (write)
            memcpy(p, buf, n);
        else
            memcpy(buf, p, n);
        len -= n;
        buf += n;
        va += n;
    }
    return 0;
}

// Without the walk cache or a fault, so that several CPUs can do it at once.
static char *present(struct space *s, uintptr_t va, bool write)
{
    // The page stays only as long as cpu_stop waits for this CPU or the space is locked.
    if (!this_cpu()->user)
        spin_assert(&layout_of(s->root)->lock);
    uint64_t *table = direct(s->root);
    for (unsigned shift = 30; shift > 12; shift -= 9) {
        uint64_t e = __atomic_load_n(&table[(va >> shift) & 511], __ATOMIC_ACQUIRE);
        if (!e)
            return NULL;
        if (is_block(e)) {
            bool ok = (e & USER) && !(write && pte_sealed(e));
            return ok ? (char *)direct((e & ADDR) + (va & (HUGE_SIZE - 1))) : NULL;
        }
        table = direct(e & ADDR);
    }
    uint64_t e = __atomic_load_n(&table[(va >> 12) & 511], __ATOMIC_ACQUIRE);
    bool ok = pte_page(e) && (e & USER) && !(write && pte_sealed(e));
    return ok ? (char *)direct((e & ADDR) + va % PAGE_SIZE) : NULL;
}

bool user_fast(struct space *s, uintptr_t va, void *buf, size_t len, bool write)
{
    if (!s->root || va >= USER_TOP || len > USER_TOP - va)
        return false;
    for (char *b = buf; len;) {
        size_t n = PAGE_SIZE - va % PAGE_SIZE;
        if (n > len)
            n = len;
        char *p = present(s, va, write);
        if (!p)
            return false;
        memcpy(write ? p : b, write ? b : p, n);
        len -= n;
        va += n;
        b += n;
    }
    return true;
}

// True if the string and its terminator fit.
bool user_fast_string(struct space *s, char *dst, uintptr_t va, size_t len)
{
    const char *p = NULL;
    for (size_t i = 0; s->root && i < len; i++, va++) {
        if (!p || !(va % PAGE_SIZE))
            p = va < USER_TOP ? present(s, va, false) : NULL;
        if (!p)
            return false;
        if (!(dst[i] = *p++))
            return true;
    }
    return false;
}

int copy_from_user(struct space *s, void *dst, uintptr_t src, size_t len)
{
    return transfer(s, src, dst, len, false);
}

// Copy up to and including a NUL, or len bytes. Returns the count. Nothing
// past the terminator is touched, so it may end right before a hole.
long string_from_user(struct space *s, char *dst, uintptr_t src, size_t len)
{
    size_t done = 0;
    while (done < len) {
        uintptr_t va = src + done;
        uint64_t slot = va < src || va >= USER_TOP ? 0 : resident(s, va, false);
        if (!slot)
            return -EFAULT;
        const char *p = direct((slot & ADDR) + va % PAGE_SIZE);
        size_t n = PAGE_SIZE - va % PAGE_SIZE;
        for (size_t i = 0; i < n && done < len; i++)
            if (!(dst[done++] = p[i]))
                return done;
    }
    return done;
}

int copy_to_user(struct space *s, uintptr_t dst, const void *src, size_t len)
{
    return transfer(s, dst, (unsigned char *)src, len, true);
}

// Atomic against EL0 on other CPUs, including through shared mappings.
int user_cas(struct space *s, uintptr_t va, unsigned *old, unsigned new)
{
    if (va & 3)
        return -EFAULT;
    uint64_t slot = resident(s, va, true);
    if (!slot)
        return -EFAULT;
    unsigned *p = direct((slot & ADDR) + va % PAGE_SIZE);
    return __atomic_compare_exchange_n(p, old, new, false, __ATOMIC_SEQ_CST,
                                       __ATOMIC_SEQ_CST) ? 0 : 1;
}
