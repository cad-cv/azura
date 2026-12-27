// userfaultfd, kernel/uffd.c: a program answers the faults of its regions.
#pragma once
#include <kernel/anonfd.h>
struct uffd;
long uffd_create(struct task *, unsigned flags);
// A fault in a watched region. 0 goes on as usual, anything else is final.
int uffd_fault(struct space *, struct region *, uintptr_t va, unsigned need, unsigned now, struct task *);
void uffd_gone(uintptr_t root); // the address space ends
extern bool uffd_used;
// kernel/regions.c. Watch or, with to NULL, release what from watches.
int region_watch(struct space *, uintptr_t, uintptr_t, struct uffd *from, struct uffd *to, unsigned flags);
// arch/common/visit.c
void user_guard(struct space *, uintptr_t, uintptr_t, bool on);
bool user_guarded(struct space *, uintptr_t va);
