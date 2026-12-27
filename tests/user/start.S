// Freestanding entry and vector worker. The kernel observer signals stop
// through the second word of a private stack mailbox.
#ifdef __x86_64__
.text
.global _start
_start:
    mov %rsp, %rbx
    and $-16, %rsp
#ifdef STATIC_PIE
    call relocate
#endif
    mov %rbx, %rdi
    call check
    mov %eax, %edi
    mov $60, %eax
    syscall
    ud2

.global worker
worker:
    movq %rdi, %xmm0
    movddup %xmm0, %xmm0
    movaps %xmm0, %xmm8
    movaps %xmm0, %xmm15
    // Rounding, and the exception flags that no instruction here changes.
    mov %edi, %r8d
    shl $13, %r8d
    or $0x1f80, %r8d
    or %edi, %r8d
    mov %r8d, -4(%rsp)
    ldmxcsr -4(%rsp)
    mov %rsi, %r12
    mov %rdi, %r13
    // The thread pointer, by arch_prctl. ARCH_SET_FS takes an address.
    mov %rdi, %rsi
    mov $0x1002, %edi
    mov $158, %eax
    syscall
    // Exercise SYSCALL return with live SIMD state before timer-only work.
    mov $99, %edi
    mov $1, %eax
    syscall
    cmp $-9, %rax
    jne 2f
    xor %r9d, %r9d
1:
    .irp reg,%xmm0,%xmm8,%xmm15
    movq \reg, %rax
    cmp %r13, %rax
    jne 2f
    pshufd $0xee, \reg, %xmm1
    movq %xmm1, %rax
    cmp %r13, %rax
    jne 2f
    .endr
    rdfsbase %rax
    cmp %r13, %rax
    jne 2f
    stmxcsr -4(%rsp)
    cmp %r8d, -4(%rsp)
    jne 2f
    inc %r9
    mov %r9, (%r12)
    cmpq $0, 8(%r12)
    je 1b
    xor %eax, %eax
    ret
2:  mov $77, %eax
    ret
#else
.text
.global _start
_start:
#ifdef STATIC_PIE
    bl relocate
#endif
    mov x0, sp
    bl check
    mov x8, #93
    svc #0
    brk #0

.global worker
worker:
    dup v0.2d, x0
    dup v8.2d, x0
    dup v31.2d, x0
    lsl x2, x0, #22
    msr fpcr, x2
    msr fpsr, x0
    msr tpidr_el0, x0
    // Exercise SVC return with live SIMD state before timer-only work.
    mov x5, x0
    mov x0, #99
    mov x8, #64
    svc #0
    cmn x0, #9
    b.ne 2f
    mov x0, x5
    mov x3, #0
1:
    .irp reg,v0,v8,v31
    umov x4, \reg\().d[0]
    cmp x4, x0
    b.ne 2f
    umov x4, \reg\().d[1]
    cmp x4, x0
    b.ne 2f
    .endr
    mrs x4, tpidr_el0
    cmp x4, x0
    b.ne 2f
    mrs x4, fpcr
    cmp x4, x2
    b.ne 2f
    mrs x4, fpsr
    cmp x4, x0
    b.ne 2f
    add x3, x3, #1
    str x3, [x1]
    ldr x4, [x1, #8]
    cbz x4, 1b
    mov x0, #0
    ret
2:  mov x0, #77
    ret
#endif
