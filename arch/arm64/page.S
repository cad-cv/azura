// page_zero(void *) and page_copy(void *dst, const void *src) on aligned
// 4 KiB frames with the MMU on. They clobber v0-v7. Every exception entry
// saves the vector registers and C code in the kernel never uses them.
.arch armv8-a+fp+simd
.text
.global page_zero
page_zero:
    add x1, x0, #4096
    movi v0.2d, #0
1:  stp q0, q0, [x0]
    stp q0, q0, [x0, #32]
    stp q0, q0, [x0, #64]
    stp q0, q0, [x0, #96]
    add x0, x0, #128
    cmp x0, x1
    b.ne 1b
    ret

.global page_copy
page_copy:
    add x2, x0, #4096
1:  ldp q0, q1, [x1]
    ldp q2, q3, [x1, #32]
    ldp q4, q5, [x1, #64]
    ldp q6, q7, [x1, #96]
    add x1, x1, #128
    stp q0, q1, [x0]
    stp q2, q3, [x0, #32]
    stp q4, q5, [x0, #64]
    stp q6, q7, [x0, #96]
    add x0, x0, #128
    cmp x0, x2
    b.ne 1b
    ret
