// Merging of equal anonymous pages, kernel/ksm.c. Off until root writes 1 to
// /sys/kernel/mm/ksm/run.
#pragma once
#include <kernel/vfs.h>
void ksm_tick(uint64_t ticks);
bool ksm_split(struct space *, uintptr_t lo, uintptr_t hi); // false without memory
bool ksm_sysfs(struct dentry *root);
// arch/common/merge.c
uintptr_t user_mergeable(struct space *, uintptr_t va);
void user_share(struct space *, uintptr_t va, uintptr_t pa, unsigned prot);
bool user_alone(struct space *, uintptr_t va, unsigned prot);
