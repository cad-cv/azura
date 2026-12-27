#!/bin/sh
# Build static init, halt and shutdown from a pinned sysvinit commit.
# Run via make, from the project root.
. ./scripts/userland-common.sh
unset MAKEFLAGS
# sysvinit 3.14
commit=6122147daea8420c12d8d6f929cfb2cd51105d68
export MUSL="$PWD/build/musl/usr"
export BUILTINS="${BUILTINS:-$(clang --target=${MACHINE:=$(uname -m)}-linux-musl --rtlib=compiler-rt -print-libgcc-file-name)}"
cc="$PWD/scripts/musl-cc.sh"
out="$PWD/build/sysvinit"
mkdir -p "$out"
cd "$out"
if [ ! -d repo ]; then
    rm -rf repo.tmp # an interrupted clone
    git clone -q https://github.com/slicer69/sysvinit repo.tmp
    mv repo.tmp repo
fi
rm -rf src
git -C repo archive "$commit" src | tar x
# musl ships no Linux UAPI headers; borrow the host's, as BusyBox does.
rm -rf uapi uapi.tmp
mkdir uapi.tmp
uapi uapi.tmp
mv uapi.tmp uapi
make -s -C src CC="$cc" CPPFLAGS="-idirafter $out/uapi" init halt shutdown
cp src/init src/halt src/shutdown "$out/"
