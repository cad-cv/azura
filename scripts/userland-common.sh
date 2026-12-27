# Shared archive verification and cross-build setup for the M11 scripts.
# prepare takes package, archive name, SHA256 and Debian mirror path.
# An optional fifth argument pins a differently compressed Debian archive.
# uapi links the host's Linux headers, which musl does not ship, into a directory.
set -eu
: "${MACHINE:=$(uname -m)}"
export MACHINE
uapi() {
    # Debian keeps asm below the target triplet, Alpine directly in include.
    asm="/usr/include/$(cc -dumpmachine)/asm"
    test -d "$asm" || asm=/usr/include/asm
    test -f "$asm/types.h" || { echo "Missing Linux headers (asm/types.h)" >&2; exit 1; }
    ln -s /usr/include/linux /usr/include/asm-generic "$asm" "$1/"
}
prepare() {
    unset MAKEFLAGS
    export MUSL="$PWD/build/musl/usr"
    export BUILTINS="$(clang --target=$MACHINE-linux-musl --rtlib=compiler-rt -print-libgcc-file-name)"
    export CC="$PWD/scripts/musl-cc.sh" AR=llvm-ar RANLIB=llvm-ranlib
    test -f "$MUSL/lib/libc.a" && test -f "$BUILTINS" || {
        echo "Missing musl or compiler-rt builtins. Use make $1 with a clang that has the runtime for $MACHINE." >&2
        exit 1
    }
    out="$PWD/build/$1"
    mkdir -p "$out"
    cd "$out"
    archive=$2
    digest=$3
    if [ ! -f "$archive" ]; then
        if [ -f "${4##*/}" ] || ! curl -fsSL --connect-timeout 10 \
                "https://sources.buildroot.net/$1/$2" -o "$archive.tmp"; then
            archive=${4##*/}
            digest=${5:-$3}
            test -f "$archive" || curl -fsSL \
                "https://deb.debian.org/debian/pool/main/b/$4" -o "$archive.tmp"
        fi
    fi
    input=$archive
    test -f "$input" || input=$archive.tmp
    echo "$digest  $input" | sha256sum -c -
    test "$input" = "$archive" || mv "$input" "$archive"
    rm -rf src
    mkdir src
    tar xf "$archive" -C src --strip-components=1
    cd src
}
