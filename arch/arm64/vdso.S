// Where a signal handler returns to if its program names no place. Unwinders
// know these two instructions and look at the one before them.
.section .sigreturn,"ax",%progbits
    nop
.global __kernel_rt_sigreturn
.type __kernel_rt_sigreturn, %function
__kernel_rt_sigreturn:
    mov x8, #139 // rt_sigreturn
    svc #0
.size __kernel_rt_sigreturn, . - __kernel_rt_sigreturn
.section .note.GNU-stack,"",%progbits
