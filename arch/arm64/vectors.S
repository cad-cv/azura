// EL1 vectors and explicit panic share the panic_dump register layout.
// Save a full frame before C dispatch. SP selects the returning task.
// EL0 entries wait for the kernel lock on the CPU stack in cpu_enter.
.arch armv8-a+fp+simd
.text
.balign 2048
.global vectors
vectors:
    .macro group sync, interrupt
        b \sync
        .balign 128
        b \interrupt
        .balign 128
        b fiq_fault
        .balign 128
        b serror_fault
        .balign 128
    .endm
    group sync_fault, irq
    group sync_fault, irq
    group user_sync, user_irq
    group sync_fault, irq

.macro save_regs
    sub sp, sp, #816
    stp x0, x1, [sp, #0]
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    stp x8, x9, [sp, #64]
    stp x10, x11, [sp, #80]
    stp x12, x13, [sp, #96]
    stp x14, x15, [sp, #112]
    stp x16, x17, [sp, #128]
    stp x18, x19, [sp, #144]
    stp x20, x21, [sp, #160]
    stp x22, x23, [sp, #176]
    stp x24, x25, [sp, #192]
    stp x26, x27, [sp, #208]
    stp x28, x29, [sp, #224]
    add x1, sp, #816
    stp x30, x1, [sp, #240]
.endm

.global panic
panic:
    msr daifset, #0xf
    save_regs
    mov x1, sp
    b panic_dump

.macro fatal label, reason
\label:
    save_regs
    adr x0, 1f
    mov x1, sp
    b panic_dump
1:  .asciz "\reason"
    .balign 4
.endm
sync_fault:
    save_regs
    mrs x0, esr_el1
    mov x1, #0x56000000
    add x1, x1, #1
    cmp x0, x1
    b.eq schedule_call
    adr x0, 1f
    mov x1, sp
    b panic_dump
1:  .asciz "unhandled synchronous exception"
    .balign 4
fatal fiq_fault, "unhandled FIQ"
fatal serror_fault, "unhandled SError"


// Software PAN. Point TTBR0 at an empty table before calling any kernel code.
// All spaces share ASID zero. Translations of the interrupted space stay
// cached, resume_task discards them if its tables change or another runs.
user_irq:
    save_regs
    mov x19, #1
    b detach
user_sync:
    save_regs
    mov x0, sp
    bl fast_call                // most small calls end here
    tbnz w0, #0, resume_quick
    mov x19, #0
detach:
    dsb ish
    adrp x2, zero_page
    and x2, x2, #0x7fffffffff   // physical address
    msr ttbr0_el1, x2
    isb
    mov x20, #1
    b dispatch
irq:
    save_regs
    mov x19, #1
    mov x20, #0
    b dispatch
schedule_call:
    mov x19, #2
    mov x20, #0
dispatch:
    mrs x2, sp_el0
    str x2, [sp, #248]
    mrs x2, elr_el1
    mrs x3, spsr_el1
    stp x2, x3, [sp, #256]
    mrs x2, fpcr
    mrs x3, fpsr
    stp x2, x3, [sp, #272]
    stp q0, q1, [sp, #288]
    stp q2, q3, [sp, #320]
    stp q4, q5, [sp, #352]
    stp q6, q7, [sp, #384]
    stp q8, q9, [sp, #416]
    stp q10, q11, [sp, #448]
    stp q12, q13, [sp, #480]
    stp q14, q15, [sp, #512]
    stp q16, q17, [sp, #544]
    stp q18, q19, [sp, #576]
    stp q20, q21, [sp, #608]
    stp q22, q23, [sp, #640]
    stp q24, q25, [sp, #672]
    stp q26, q27, [sp, #704]
    stp q28, q29, [sp, #736]
    stp q30, q31, [sp, #768]

    mrs x2, tpidr_el0
    str x2, [sp, #800]
    cbz x20, 1f
    mov x0, sp
    mov x1, x19
    mov x21, sp
    mrs x2, tpidr_el1
    ldr x2, [x2]
    mov sp, x2
    bl cpu_enter
    cbz w0, cpu_idle            // evicted, the task stack may be gone
    tbnz w0, #2, switched
    mov sp, x21
    tbnz w0, #1, shared
1:  mov x0, sp
    mov x1, x19
    bl exception_dispatch
    // AAPCS64 returns {frame, root} in x0 and x1.
resume:
    cbz x0, cpu_idle
    mov sp, x0
    cbz x1, 1f
    dsb ishst
    msr ttbr0_el1, x1
    isb
    mrs x2, tcr_el1
    tbz x2, #7, 2f              // boot disabled TTBR0 walks on this CPU
    bic x2, x2, #0x80
    msr tcr_el1, x2
    isb
2:  bl cpu_unlock               // off the old stack, EL0 owns nothing shared
1:  clrex
    ldr x2, [sp, #800]
    msr tpidr_el0, x2
    ldr x2, [sp, #248]
    msr sp_el0, x2
    ldp x2, x3, [sp, #256]
    msr elr_el1, x2
    msr spsr_el1, x3
    ldp x2, x3, [sp, #272]
    msr fpcr, x2
    msr fpsr, x3
    ldp q0, q1, [sp, #288]
    ldp q2, q3, [sp, #320]
    ldp q4, q5, [sp, #352]
    ldp q6, q7, [sp, #384]
    ldp q8, q9, [sp, #416]
    ldp q10, q11, [sp, #448]
    ldp q12, q13, [sp, #480]
    ldp q14, q15, [sp, #512]
    ldp q16, q17, [sp, #544]
    ldp q18, q19, [sp, #576]
    ldp q20, q21, [sp, #608]
    ldp q22, q23, [sp, #640]
    ldp q24, q25, [sp, #672]
    ldp q26, q27, [sp, #704]
    ldp q28, q29, [sp, #736]
    ldp q30, q31, [sp, #768]
    b resume_quick
shared:                         // page_zero and page_copy use v0-v7, C code none
    ldp q0, q1, [sp, #288]
    ldp q2, q3, [sp, #320]
    ldp q4, q5, [sp, #352]
    ldp q6, q7, [sp, #384]
resume_quick:                   // only the general registers were touched
    ldp x0, x1, [sp, #0]
    ldp x2, x3, [sp, #16]
    ldp x4, x5, [sp, #32]
    ldp x6, x7, [sp, #48]
    ldp x8, x9, [sp, #64]
    ldp x10, x11, [sp, #80]
    ldp x12, x13, [sp, #96]
    ldp x14, x15, [sp, #112]
    ldp x16, x17, [sp, #128]
    ldp x18, x19, [sp, #144]
    ldp x20, x21, [sp, #160]
    ldp x22, x23, [sp, #176]
    ldp x24, x25, [sp, #192]
    ldp x26, x27, [sp, #208]
    ldp x28, x29, [sp, #224]
    ldr x30, [sp, #240]
    add sp, sp, #816
    eret

switched:                       // the task sleeps, its stack belongs to others
    bl cpu_switched
    b resume

// Leave the last task's stack before releasing the lock around WFI.
.global cpu_idle
cpu_idle:
    mrs x2, tpidr_el1
    ldr x2, [x2]
    mov sp, x2
    mov x29, xzr
    bl idle_dispatch
    b resume
