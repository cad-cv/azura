// Copied below 1 MiB for cpu_on. A CPU starts here in real mode, turns on long
// mode with the table that also maps low memory, and goes to secondary_start.
.section .rodata
.balign 16
.global trampoline, trampoline_end, trampoline_table
.code16
trampoline:
    cli
    cld
    mov %cs, %ax
    mov %ax, %ds
    movzwl %ax, %ebx
    shl $4, %ebx                // our physical address
    lea (gdt - trampoline)(%ebx), %eax
    mov %eax, (gdtr - trampoline + 2)
    lea (long - trampoline)(%ebx), %eax
    mov %eax, (target - trampoline)
    lgdtl (gdtr - trampoline)
    mov $0xa0, %eax             // PAE and global pages
    mov %eax, %cr4
    mov (trampoline_table - trampoline), %eax
    mov %eax, %cr3
    mov $0xc0000080, %ecx
    rdmsr
    or $0x900, %eax             // LME and NXE
    wrmsr
    mov $0x80010001, %eax
    mov %eax, %cr0
    ljmpl *(target - trampoline)
.code64
long:
    mov (trampoline_table - trampoline + 8)(%rbx), %rax
    mov (trampoline_table - trampoline + 16)(%rbx), %rdi
    jmp *%rax
.balign 8
gdt:
    .quad 0, 0x00af9b000000ffff, 0x00cf93000000ffff
gdtr:
    .word 23
    .long 0
.balign 8
target:
    .long 0
    .word 8
.balign 8
trampoline_table:
    .quad 0, 0, 0
trampoline_end:
.section .note.GNU-stack,"",@progbits
