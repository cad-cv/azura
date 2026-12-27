// The last step of the loader, copied to a page of its own below 4 GiB that the
// kernel does not cover. jump_start(from, to, size, entry, table, stack) runs
// after the boot services: it moves to the given four-level table, through 32-bit
// code if the firmware had five levels, copies the image and enters it.
.section .rdata,"dr"
.balign 16
.global jump_start, jump_end
jump_start:                     // rcx, rdx, r8, r9, table and stack behind the home space
    cli
    cld
    mov %rcx, %rsi
    mov %rdx, %rdi
    mov %r8, %rcx
    mov 40(%rsp), %rbx
    mov 48(%rsp), %rsp
    lea jump_start(%rip), %rbp
    lea gdt(%rip), %rax
    mov %rax, gdt_pointer+2(%rip)
    lgdt gdt_pointer(%rip)
    mov %cr4, %rax
    bt $12, %eax
    jnc 2f
    lea 1f(%rip), %rax
    pushq $8
    push %rax
    lretq
.code32
1:  mov $24, %eax               // paging goes off and on again
    mov %eax, %ds
    mov %eax, %es
    mov %eax, %ss
    mov %cr0, %eax
    btr $31, %eax
    mov %eax, %cr0
    mov %cr4, %eax
    btr $12, %eax
    mov %eax, %cr4
    mov %ebx, %cr3
    mov %cr0, %eax
    bts $31, %eax
    mov %eax, %cr0
    pushl $16
    lea (2f - jump_start)(%ebp), %eax
    push %eax
    lretl
.code64
2:  mov %rbx, %cr3
    mov $24, %eax
    mov %eax, %ds
    mov %eax, %es
    mov %eax, %ss
    pushq $16
    lea 3f(%rip), %rax
    push %rax
    lretq
3:  rep movsb
    jmp *%r9
.balign 8
gdt:
    .quad 0, 0x00cf9b000000ffff, 0x00af9b000000ffff, 0x00cf93000000ffff
gdt_pointer:
    .word 31
    .quad 0
jump_end:

#ifdef LOADER_TEST
// jump_five(table, stack): five levels, as some firmware has them.
.global jump_five, jump_five_end
.balign 16
jump_five:
    mov %rcx, %rbx
    mov (%rsp), %r10
    mov %rsp, %r11
    mov %rdx, %rsp
    lea jump_five(%rip), %rbp
    lea gdt5(%rip), %rax
    mov %rax, gdt5_pointer+2(%rip)
    lgdt gdt5_pointer(%rip)
    lea 1f(%rip), %rax
    pushq $8
    push %rax
    lretq
.code32
1:  mov %cr0, %eax
    btr $31, %eax
    mov %eax, %cr0
    mov %cr4, %eax
    bts $12, %eax
    mov %eax, %cr4
    mov %ebx, %cr3
    mov %cr0, %eax
    bts $31, %eax
    mov %eax, %cr0
    pushl $16
    lea (2f - jump_five)(%ebp), %eax
    push %eax
    lretl
.code64
2:  mov %r11, %rsp
    add $8, %rsp
    jmp *%r10
.balign 8
gdt5:
    .quad 0, 0x00cf9b000000ffff, 0x00af9b000000ffff, 0x00cf93000000ffff
gdt5_pointer:
    .word 31
    .quad 0
jump_five_end:
#endif
