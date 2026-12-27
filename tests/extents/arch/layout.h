// The kernel's layout, but with a direct map that leaves host pointers alone.
#include_next <arch/layout.h>
#undef KBASE
#define KBASE 0ul
