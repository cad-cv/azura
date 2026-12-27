// force_access: memory access of a debugger, which ignores page protection.
#include <kernel/smp.h>
#include <kernel/vfs.h>
#include "tables.h"

// Give a private page its own frame without changing what EL0 may do to it.
static bool detach_page(struct space *s, uint64_t *slot, uintptr_t va)
{
    uintptr_t old = *slot & ADDR;
    if (page_refs(old) == 1)
        return true;
    uintptr_t pa = frame_alloc();
    if (!pa)
        return false;
    cpu_quiesce_range(s->root, va & ~(PAGE_SIZE - 1), (va | (PAGE_SIZE - 1)) + 1);
    page_copy(direct(pa), direct(old));
    *slot = (*slot & ~(ADDR | FILEPG)) | pa;
    free_pages(old, 1);
    return true;
}

// Returns the bytes moved before the first hole. A breakpoint written into
// program text must reach neither the file nor other processes.
size_t force_access(struct space *s, uintptr_t va, void *buf, size_t len, bool write)
{
    size_t done = 0;
    while (done < len && va + done < USER_TOP) {
        uintptr_t at = va + done;
        size_t n = PAGE_SIZE - at % PAGE_SIZE;
        if (n > len - done)
            n = len - done;
        char *p = (char *)buf + done;
        if (write ? copy_to_user(s, at, p, n) : copy_from_user(s, p, at, n)) {
            uint64_t *slot = copy_cold() ? NULL : user_force(s, at);
            if (s->oom || !slot)
                break;
            if (write && ((*slot & SHARED) || !detach_page(s, slot, at)))
                break;
            char *page = direct((*slot & ADDR) + at % PAGE_SIZE);
            memcpy(write ? page : p, write ? p : page, n);
            if (write && pte_exec(*slot)) {
                clean_code(*slot & ADDR);
                publish_code();
            }
        }
        done += n;
    }
    return done;
}
