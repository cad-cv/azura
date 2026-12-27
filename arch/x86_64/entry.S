// Interrupts, exceptions and SYSCALL. Each builds a struct frame, see
// arch/frame.h, on the task's stack, whose top is TSS.rsp0. Entries from user
// space detach its tables and wait for the kernel lock on the CPU stack in
// cpu_enter. exception_dispatch returns the frame and table that go on.
#define X(n) (8 * (n))
#define SHOWN 248
#define FX 256
// FXSAVE leaves its last 48 bytes to software.
#define TLS 720
#define GSBASE 728
#define NEXT 744
#define FORM 752
#define VECTOR 760
#define ERROR 768
#define PC 776
#define CS 784
#define PSR 792
#define USP 800
#define SS 808
#define SIZE 816
#define UPPER (SIZE + 4 * 4096 - 832) // struct xstate behind the stack
#define PARTS (UPPER + 512)
#define AVX 4
#define CPU_STACK %gs:0
#define SCRATCH %gs:16
#define KERNEL_CR3 %gs:24
#define RSP0 %gs:48
#define SCHEDULE 0x2f

.macro save
    sub $VECTOR, %rsp
    mov %rdi, X(9)(%rsp)
    mov %rsi, X(10)(%rsp)
    mov %rdx, X(11)(%rsp)
    mov %r10, X(12)(%rsp)
    mov %r8, X(13)(%rsp)
    mov %r9, X(14)(%rsp)
    mov %rax, X(15)(%rsp)
    mov %rbx, X(16)(%rsp)
    mov %rcx, X(17)(%rsp)
    mov %r11, X(18)(%rsp)
    mov %r12, X(19)(%rsp)
    mov %r13, X(20)(%rsp)
    mov %r14, X(21)(%rsp)
    mov %r15, X(22)(%rsp)
    mov %rbp, X(29)(%rsp)
.endm

.macro restore
    mov X(9)(%rsp), %rdi
    mov X(10)(%rsp), %rsi
    mov X(11)(%rsp), %rdx
    mov X(12)(%rsp), %r10
    mov X(13)(%rsp), %r8
    mov X(14)(%rsp), %r9
    mov X(16)(%rsp), %rbx
    mov X(17)(%rsp), %rcx
    mov X(18)(%rsp), %r11
    mov X(19)(%rsp), %r12
    mov X(20)(%rsp), %r13
    mov X(21)(%rsp), %r14
    mov X(22)(%rsp), %r15
    mov X(29)(%rsp), %rbp
.endm

.text
.balign 16
.global vectors
vectors:
.set n, 0
.rept 256
    .balign 16
    .if n == 1
        jmp debug
    .elseif n == 2 || n == 8 || n == 18
        .if n != 8
            pushq $0
        .endif
        pushq $n
        jmp untrusted
    .else
        .if !(n == 10 || n == 11 || n == 12 || n == 13 || n == 14 || n == 17 || n == 21 || n == 29 || n == 30)
            pushq $0
        .endif
        pushq $n
        jmp trap
    .endif
    .set n, n + 1
.endr

// A program that single-steps or watches MOV SS before SYSCALL gets here in
// syscall_entry, with its own stack and GS. Only take traps from user space.
debug:
    testb $3, 8(%rsp)
    jz 1f
    swapgs
    mov %rax, SCRATCH
    mov %rsp, %rax
    mov RSP0, %rsp
    pushq 32(%rax)
    pushq 24(%rax)
    pushq 16(%rax)
    pushq 8(%rax)
    pushq (%rax)
    mov SCRATCH, %rax
    pushq $0
    pushq $1
    save
    cld
    jmp user_trap
1:  push %rax
    xor %eax, %eax
    mov %rax, %dr7
    mov %rax, %dr6
    pop %rax
    iretq

// NMI, double fault and machine check, on their own stack with either GS.
untrusted:
    save
    cld
    mov $0xc0000101, %ecx
    rdmsr
    test %edx, %edx
    js 1f
    swapgs
1:  mov %rsp, %rdi
    call trap_fatal

trap:
    save
    cld
    testb $3, CS(%rsp)
    jz kernel_trap
    swapgs
    lfence
user_trap:
    movq $0, FORM(%rsp)
    mov %rsp, %rdi
    call trap_note              // 1 for an interrupt
    mov %eax, %ebx

// User tables must not stay in reach of the CPU while another may free them.
detach:
    mov KERNEL_CR3, %rax
    mov %rax, %cr3
    rdfsbase %rax
    mov %rax, TLS(%rsp)
    swapgs
    rdgsbase %rax
    swapgs
    mov %rax, GSBASE(%rsp)
    fxsave64 FX(%rsp)
    // Few programs have anything in the upper halves right now. Afterwards they
    // are zero on this CPU as long as it is in the kernel.
    movq $0, PARTS(%rsp)
    mov cpu_avx(%rip), %eax
    test %eax, %eax
    jz 2f
    cmp $2, %eax                // XGETBV tells which parts are in use
    jne 1f
    mov $1, %ecx
    xgetbv
    test $AVX, %al
    jz 2f
1:  mov $AVX, %eax
    xor %edx, %edx
    xsave64 UPPER(%rsp)
    vzeroupper
2:
    mov %rsp, %r12
    mov CPU_STACK, %rsp
    mov %r12, %rdi
    mov %rbx, %rsi
    xor %ebp, %ebp
    call cpu_enter
    test %eax, %eax
    jz cpu_idle                 // evicted, the task stack may be gone
    test $4, %al
    jnz switched
    mov %r12, %rsp
    test $2, %al
    jnz resume_shared
dispatch:
    mov %rsp, %rdi
    mov %ebx, %esi
    call exception_dispatch
    // The frame in rax and the user tables in rdx.
resume:
    test %rax, %rax
    jz cpu_idle
    mov %rax, %rsp
    test %rdx, %rdx
    jz resume_kernel
    mov %rsp, %rdi
    call user_prepare           // returns CR3
    mov %rax, %cr3
    call cpu_unlock             // off the old stack, user space owns nothing shared
    testb $AVX, PARTS(%rsp)
    jz 1f
    mov $AVX, %eax
    xor %edx, %edx
    xrstor64 UPPER(%rsp)
1:  fxrstor64 FX(%rsp)          // also MXCSR
    mov TLS(%rsp), %rax
    wrfsbase %rax
    mov GSBASE(%rsp), %rax
    swapgs
    wrgsbase %rax
    cmpl $2, FORM(%rsp)
    restore
    mov X(15)(%rsp), %rax
    jne 1f
    mov PC(%rsp), %rcx
    mov PSR(%rsp), %r11
    mov USP(%rsp), %rsp
    sysretq
1:  lea PC(%rsp), %rsp
    iretq

resume_kernel:
    restore
    mov X(15)(%rsp), %rax
    lea PC(%rsp), %rsp
    iretq

kernel_trap:
    movq $0, FORM(%rsp)
    mov $2, %ebx
    cmpl $SCHEDULE, VECTOR(%rsp)
    je dispatch
    mov %rsp, %rdi
    cmpl $32, VECTOR(%rsp)
    jb 1f
    mov VECTOR(%rsp), %edi
    call intc_note
    test %al, %al
    jnz resume_kernel           // a note for irq_wait is all it takes
    mov $1, %ebx
    jmp dispatch
1:  call trap_fatal

switched:                       // the task sleeps, its stack belongs to others
    call cpu_switched
    jmp resume

.balign 16
.global syscall_entry
syscall_entry:
    swapgs
    mov %rsp, SCRATCH
    mov RSP0, %rsp
    pushq $0x2b
    pushq SCRATCH
    pushq %r11
    pushq $0x33
    pushq %rcx
    pushq $0
    pushq $0x100
    save
    mov %rcx, NEXT(%rsp)
    mov %rsp, %rdi
    call syscall_quick          // most small calls end here
    xor %ebx, %ebx
    test %al, %al
    jz detach
resume_quick:                   // only the general registers were touched
    restore
    mov X(0)(%rsp), %rax
    mov PC(%rsp), %rcx
    mov PSR(%rsp), %r11
    mov USP(%rsp), %rsp
    swapgs
    sysretq

resume_shared:                  // detach has cleared the upper halves
    testb $AVX, PARTS(%rsp)
    jz 1f
    mov $AVX, %eax
    xor %edx, %edx
    xrstor64 UPPER(%rsp)
1:  cmpl $0, FORM(%rsp)         // FRAME_CALL, the result is in the view
    jne resume_quick
    restore                     // a fault or a kick, the frame is as it was
    mov X(15)(%rsp), %rax
    swapgs
    lea PC(%rsp), %rsp
    iretq

// Leave the last task's stack before releasing the lock around HLT.
.global cpu_idle
cpu_idle:
    mov CPU_STACK, %rsp
    xor %ebp, %ebp
    call idle_dispatch
    jmp resume

// panic(reason) reports the registers of its caller.
.global panic
panic:
    cli
    mov %rsp, %rax
    and $~15, %rsp
    pushq $0x18
    pushq %rax
    pushfq
    pushq $0x10
    pushq (%rax)
    pushq $0
    pushq $0x101
    save
    mov %rdi, %rsi
    mov %rsp, %rdi
    call panic_frame

// page_zero(void *) and page_copy(void *dst, const void *src) on whole frames.
.global page_zero
page_zero:
    xor %eax, %eax
    mov $512, %ecx
    rep stosq
    ret
.global page_copy
page_copy:
    mov $512, %ecx
    rep movsq
    ret

.section .note.GNU-stack,"",@progbits
