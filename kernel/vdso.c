// The vDSO: vdso_map puts it above the stack of a new image, clock_scale
// prepares the arithmetic of the clock. See include/kernel/vdso.h.
#include <kernel/user.h>
#include <kernel/mm.h>
#include <kernel/vdso.h>

union vdso_page vdso_page __attribute__((aligned(PAGE_SIZE)));

// The largest scale below 2^64, rounded up. Then the error stays under a
// nanosecond for centuries, and a deadline that was turned into ticks has
// passed once the counter reaches it.
void clock_scale(uint64_t frequency)
{
    uint64_t scale = 1000000000 / frequency, rest = 1000000000 % frequency;
    unsigned shift = 0;
    while (!(scale >> 63)) {
        rest *= 2;
        scale = scale * 2 + (rest >= frequency);
        if (rest >= frequency)
            rest -= frequency;
        shift++;
    }
    vdso_page.data.shift = shift;
    vdso_page.data.scale = scale + (rest && scale != UINT64_MAX);
}

static uintptr_t frame(size_t offset)
{
    extern char vdso_image[];
    return offset < PAGE_SIZE ? physical(vdso_image) + offset : physical(&vdso_page) + offset - PAGE_SIZE;
}

bool vdso_map(struct image *im)
{
    realtime_offset(); // reads the hardware clock the first time
    im->vdso = USER_TOP - VDSO_SIZE;
    return region_fill(&im->space, &(struct region){.start = im->vdso, .end = USER_TOP, .kind = VDSO, .prot = 5,
                                                    .flags = R_SHARED | R_FIXED | R_RDONLY}, frame);
}
