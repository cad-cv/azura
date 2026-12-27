/* Load at virt physical addresses, link all kernel pointers in TTBR1.
 * QEMU enters through the physical alias of _start. */
ENTRY(boot_pa)
BASE = 0xffffff8000000000;
boot_pa = _start - BASE;
SECTIONS {
    . = BASE + 0x40200000;
    .text : AT(ADDR(.text) - BASE) { *(.text.boot) *(.text*) }
    . = ALIGN(4096);
    ro_start = .;
    .rodata : AT(ADDR(.rodata) - BASE) { *(.rodata*) }
    . = ALIGN(4096);
    rw_start = .;
    .data : AT(ADDR(.data) - BASE) { *(.data*) }
    .bss (NOLOAD) : AT(ADDR(.bss) - BASE) {
        bss_start = .;
        *(.bss*) *(COMMON)
        . = ALIGN(8);
        bss_end = .;
    }
    .stack (NOLOAD) : AT(ADDR(.stack) - BASE) {
        . = ALIGN(16);
        stack_bottom = .;
        . += 0x4000;
        stack_top = .;
        . = ALIGN(4096);
    }
    /* Subsequent RAM blocks already map data and stacks RW, PXN. */
    ASSERT(rw_start <= BASE + 0x40400000, "extend kernel L3 mapping")
    .archive : AT(ADDR(.archive) - BASE) { *(.archive) }
    . = ALIGN(4096);
    kernel_end = .;
}
