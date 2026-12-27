// Embed both clang-built probes verbatim. End symbols bound ELF reads
// independently of any lengths claimed by the program headers.
.section .rodata,"a"
.balign 8
.global probe, probe_end, pie, pie_end
probe:
.incbin "build/user/exec"
probe_end:
.balign 8
pie:
.incbin "build/user/pie"
pie_end:
