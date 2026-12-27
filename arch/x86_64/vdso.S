// Where a signal handler returns to if its program names no place. Linux
// leaves that to the program on x86_64, this kernel does not insist. Handlers
// return behind the nops, see VDSO_SIGRETURN.
.section .sigreturn,"ax",@progbits
    .fill 4, 1, 0x90
    mov $15, %eax // rt_sigreturn
    syscall
.section .note.GNU-stack,"",@progbits
