// Look up single properties in the device tree QEMU leaves at RAM_BASE.
#include <kernel/irq.h>
#include <kernel/mm.h>
#include <kernel/vfs.h>

uint64_t fdt_cells(const char *p, unsigned cells)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < cells * 4; i++)
        v = v << 8 | (unsigned char)p[i];
    return v;
}

const char *fdt_find(const char *node, const char *property, unsigned *len)
{
    const char *dt = direct(RAM_BASE);
    unsigned size = fdt_cells(dt + 4, 1), i = fdt_cells(dt + 8, 1), strings = fdt_cells(dt + 12, 1);
    unsigned prefix = 0;
    while (node[prefix])
        prefix++;
    if (fdt_cells(dt, 1) != 0xd00dfeed || size > (2 << 20) || strings >= size)
        return NULL;
    bool inside = false;
    while (i + 4UL <= size) {
        unsigned tag = fdt_cells(dt + i, 1);
        i += 4;
        if (tag == 1) {
            inside = size - i > prefix && !memcmp(dt + i, node, prefix);
            while (i < size && dt[i])
                i++;
            i++;
        } else if (tag == 3 && i + 8 <= size) {
            unsigned n = fdt_cells(dt + i, 1), name = fdt_cells(dt + i + 4, 1);
            i += 8;
            if (n > size - i || name >= size - strings)
                return NULL;
            if (inside && same(dt + strings + name, property)) {
                *len = n;
                return dt + i;
            }
            i += n;
        } else if (tag == 2)
            inside = false; // properties come before child nodes
        else if (tag != 4)
            return NULL;
        i = (i + 3) & ~3U;
    }
    return NULL;
}
