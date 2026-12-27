// Keep the boot archive separate from the early PC-relative kernel.
// The linker reserves its pages before kernel_end.
.section .archive,"a"
.global archive_start, archive_end
archive_start:
.incbin ARCHIVE
archive_end:
