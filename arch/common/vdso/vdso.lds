/* One page with one segment. The kernel maps struct vdso_data right behind it. */
PHDRS
{
    text PT_LOAD FILEHDR PHDRS FLAGS(5);
    dynamic PT_DYNAMIC FLAGS(4);
    eh_frame_hdr PT_GNU_EH_FRAME;
}
SECTIONS
{
    . = SIZEOF_HEADERS;
    .hash : { *(.hash) } :text
    .gnu.hash : { *(.gnu.hash) }
    .dynsym : { *(.dynsym) }
    .dynstr : { *(.dynstr) }
    .gnu.version : { *(.gnu.version) }
    .gnu.version_d : { *(.gnu.version_d) }
    .dynamic : { *(.dynamic) } :text :dynamic
    .rodata : { *(.rodata*) } :text
    .eh_frame_hdr : { *(.eh_frame_hdr) } :text :eh_frame_hdr
    .eh_frame : { KEEP(*(.eh_frame)) } :text
    .text : { *(.text*) }
    ASSERT(. <= 4080, "the vDSO outgrew its page")
    . = 4080; /* VDSO_SIGRETURN */
    .sigreturn : { *(.sigreturn) }
    ASSERT(. <= 4096, "the vDSO outgrew its page")
    vdso_data = 4096;
    /DISCARD/ : { *(.data*) *(.bss*) *(.got*) *(.plt*) *(.note*) *(.comment*) }
}
