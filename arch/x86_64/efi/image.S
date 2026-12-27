// The kernel inside the loader. KERNEL names the stripped ELF file.
.section .rdata,"dr"
.balign 4096
.global kernel_elf
kernel_elf:
    .incbin KERNEL
