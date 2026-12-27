// Included before every kernel source (ARCH_FLAGS). Declarations are hidden too,
// which -fvisibility leaves out, so nothing goes through the GOT: LLD 18 cuts the
// upper half off addresses when it turns "cmp x@GOTPCREL(%rip)" into "cmp $x".
#ifndef __ASSEMBLER__
#pragma GCC visibility push(hidden)
#endif
