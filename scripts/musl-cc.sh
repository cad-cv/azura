#!/bin/sh
# Clang driver for M11 configure probes, object builds and static links.
# The caller exports MUSL and BUILTINS via userland-common.sh.
set -eu
: "${MACHINE:=$(uname -m)}"
compile() {
    exec clang --target=$MACHINE-linux-musl --sysroot="$MUSL" -I"$MUSL/include" \
        -O2 -std=gnu11 "$@"
}
for arg do
    case "$arg" in -c|-E|-S|-M|-MM|--version) compile "$@";; esac
done
lib=$MUSL/lib
compile -nostdlib -static -fuse-ld=lld -Wl,-z,max-page-size=4096 \
    "$lib/crt1.o" "$lib/crti.o" "$@" "$lib/libc.a" "$BUILTINS" "$lib/crtn.o"
