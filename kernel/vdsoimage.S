// The linked vDSO, a whole page. The Makefile builds build/vdso.so from
// arch/common/vdso and arch/$(ARCH)/vdso.S.
.section .rodata.vdso,"a"
.balign 4096
.global vdso_image
vdso_image:
.incbin VDSO
.balign 4096
.section .note.GNU-stack,"",%progbits
