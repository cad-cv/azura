// _start is entered by efi/loader.c in long mode through identity mapped memory,
// with interrupts off. secondary_start gets the physical struct cpu in rdi from
// trampoline.S on a table that has both maps.
.section .text.boot,"ax"
.global _start
_start:
    cli
    cld
    lea stack_top(%rip), %rsp
    xor %ebp, %ebp
#ifdef CONFIG_KTEST
    lea bss_probe(%rip), %rax   // the boot test wants to see this cleared
    mov %rax, (%rax)
#endif
    lea bss_start(%rip), %rdi
    lea bss_end(%rip), %rcx
    sub %rdi, %rcx
    xor %eax, %eax
    rep stosb
    call mmu_enable
    movabs $higher, %rax
    jmp *%rax
higher:
    movabs $stack_top, %rsp
    lea cpus(%rip), %rdi
    call cpu_setup
    call mmu_detach
    call kmain
1:  hlt
    jmp 1b

.global secondary_start
secondary_start:
    cli
    cld
    movabs $1f, %rax
    jmp *%rax
1:  movabs $0xffff800000000000, %rax
    add %rax, %rdi
    mov (%rdi), %rsp
    xor %ebp, %ebp
    call cpu_setup
    call mmu_detach
    call secondary_main
    jmp cpu_idle
.section .note.GNU-stack,"",@progbits
