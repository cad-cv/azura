// System calls on anonymous memory that was never touched, private and
// shared. The scenarios are in cold.h and coldproc.h.
#include "coldproc.h"

int main(void)
{
    for (int shared = 0; shared < 2; shared++)
        for (int round = 0; round < 2; round++) {
            char *p = mmap(COLD_BASE, COLD_PAGES * PAGE, 3,
                           MAP_FIXED | MAP_ANONYMOUS | (shared ? MAP_SHARED : MAP_PRIVATE), -1, 0);
            assert(p == COLD_BASE);
            hot = true;
            scenarios(shared);
            hot = false;
            scenarios(shared);
            assert(!munmap(p, COLD_PAGES * PAGE));
        }
    puts("cold ok");
}
