// _start accepts virt EL1 or EL2 entry and preserves x0.
// Enter C on SP_EL1 with masked interrupts and cleared BSS.
// PSCI enters secondary_start with the physical struct cpu in x0.
.section .text.boot,"ax"
.global _start
_start:
    mov x21, xzr
    b entry
.global secondary_start
secondary_start:
    mov x21, #1
entry:
    msr daifset, #0xf
    mrs x2, CurrentEL
    cmp x2, #8
    b.ne el1
    mov x1, #(1 << 31)          // AArch64 EL1
    msr hcr_el2, x1
    msr cptr_el2, xzr
    mov x1, #3                  // Permit EL1 physical counter and timer
    msr cnthctl_el2, x1
    msr cntvoff_el2, xzr
    mrs x1, id_aa64pfr0_el1     // GICv3: let EL1 use the system registers
    ubfx x1, x1, #24, #4
    cbz x1, 1f
    mov x1, #0xf
    msr s3_4_c12_c9_5, x1       // ICC_SRE_EL2
    isb
1:
    mov x1, #0x3c5              // DAIF masked, EL1h
    msr spsr_el2, x1
    adr x1, el1
    msr elr_el2, x1
    eret
el1:
    msr spsel, #1
    mov x1, #(3 << 20)
    msr cpacr_el1, x1
    mov x1, #3                  // The vDSO reads the counter
    msr cntkctl_el1, x1
    isb
    mov x19, x0
    cbnz x21, secondary
    adrp x1, stack_top
    add x1, x1, :lo12:stack_top
    mov sp, x1
    mov x29, xzr
    adr x1, vectors
    msr vbar_el1, x1
    isb
#ifdef CONFIG_KTEST
    // Defeat QEMU's implicit ELF zero fill for the boot test.
    adrp x1, bss_probe
    add x1, x1, :lo12:bss_probe
    str x1, [x1]
#endif
    adrp x1, bss_start
    add x1, x1, :lo12:bss_start
    adrp x2, bss_end
    add x2, x2, :lo12:bss_end
1:  cmp x1, x2
    b.hs 2f
    str xzr, [x1], #8
    b 1b
2:  bl mmu_enable
    ldr x1, =higher
    br x1
higher:
    ldr x1, =stack_top
    mov sp, x1
    ldr x1, =cpus
    msr tpidr_el1, x1
    bl detach_identity
    mov x0, x19
    bl kmain
3:  wfe
    b 3b

// The CPU stack is a high address at offset 0 of struct cpu.
secondary:
    ldr x20, =0xffffff8000000000
    ldr x1, [x19]
    sub x1, x1, x20
    mov sp, x1
    mov x29, xzr
    adr x1, vectors
    msr vbar_el1, x1
    isb
    bl mmu_join
    ldr x1, =secondary_high
    br x1
secondary_high:
    add x19, x19, x20
    ldr x1, [x19]
    mov sp, x1
    msr tpidr_el1, x19
    bl detach_identity
    bl secondary_main
    b cpu_idle

detach_identity:
    adr x1, vectors
    msr vbar_el1, x1
    // Disable TTBR0 walks and evict cached identity translations.
    dsb sy
    mrs x1, tcr_el1
    orr x1, x1, #0x80
    msr tcr_el1, x1
    msr ttbr0_el1, xzr
    isb
    tlbi vmalle1
    dsb sy
    isb
    ret
