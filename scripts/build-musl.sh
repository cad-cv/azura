#!/bin/sh
# Build the pinned static and shared libc and startup objects in a local sysroot.
# Run from the project root, optionally setting JOBS for make.
set -eu
: "${MACHINE:=$(uname -m)}"
version=1.2.5
mkdir -p build/musl
cd build/musl
archive=musl-$version.tar.gz
if [ ! -f "$archive" ]; then
    curl -fsSL --connect-timeout 8 "https://sources.buildroot.net/musl/$archive" -o "$archive.tmp" ||
        curl -fsSL "https://musl.libc.org/releases/$archive" -o "$archive.tmp"
    mv "$archive.tmp" "$archive"
fi
echo "a9a118bbe84d8764da0ea0d28b3ab3fae8477fc7e4085d90102b8596fc7c75e4  $archive" | sha256sum -c --status -
tar xf "$archive"
root=$PWD
cd musl-$version
# Linux ignores the obsolete CLONE_DETACHED bit. Emit the supported ABI exactly.
sed -i "s/CLONE_DETACHED/0/g" src/thread/pthread_create.c
LDFLAGS="-fuse-ld=lld -Wl,-z,max-page-size=4096" CC="clang --target=$MACHINE-linux-musl" AR=llvm-ar RANLIB=llvm-ranlib \
    ./configure --prefix=/usr --target=$MACHINE-linux-musl --enable-shared --syslibdir=/lib \
    --disable-wrapper > "$root/configure.log"
unset MAKEFLAGS
make -s -j"${JOBS:-6}" LIBCC="$(clang --target=$MACHINE-linux-musl --rtlib=compiler-rt -print-libgcc-file-name)" DESTDIR="$root" install
