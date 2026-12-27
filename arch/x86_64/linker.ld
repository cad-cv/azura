/* Linked in the upper half and loaded at BASE's distance below by efi/loader.c.
 * _start runs through the identity map of the firmware. */
ENTRY(boot_pa)
BASE = 0xffff800000000000;
boot_pa = _start - BASE;
SECTIONS {
    . = BASE + 0x2000000;
    image_start = .;
    .text : AT(ADDR(.text) - BASE) { *(.text.boot) *(.text*) }
    . = ALIGN(4096);
    ro_start = .;
    .rodata : AT(ADDR(.rodata) - BASE) { *(.rodata*) }
    . = ALIGN(4096);
    rw_start = .;
    .data : AT(ADDR(.data) - BASE) { *(.data*) got_start = .; *(.got) got_end = .; *(.got.plt) }
    ASSERT(got_start == got_end, "a symbol goes through the GOT, see arch/hidden.h")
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
    /* Later blocks map data and stacks RW, NX. */
    ASSERT(rw_start <= BASE + 0x2400000, "extend the image tables of mmu.c")
    .archive : AT(ADDR(.archive) - BASE) { *(.archive) }
    . = ALIGN(4096);
    kernel_end = .;
    /DISCARD/ : { *(.eh_frame*) *(.note*) }
}
