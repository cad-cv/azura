#!/bin/sh
# Build static e2fsck and resize2fs for the initramfs, which checks the root
# and lets it grow, so that neither needs a library.
# Run via make, optionally setting JOBS.
. ./scripts/userland-common.sh
archive=e2fsprogs-1.47.2.tar.xz
mkdir -p build/e2fsprogs
test -f "build/e2fsprogs/$archive" || {
    curl -fsSL --connect-timeout 10 -o "build/e2fsprogs/$archive.part" \
        "https://cdn.kernel.org/pub/linux/kernel/people/tytso/e2fsprogs/v1.47.2/$archive"
    mv "build/e2fsprogs/$archive.part" "build/e2fsprogs/$archive"
}
# prepare checks the digest from kernel.org's signed sha256sums.asc.
prepare e2fsprogs "$archive" \
    08242e64ca0e8194d9c1caad49762b19209a06318199b63ce74ae4ef2d74e63c \
    e2fsprogs/unused

# musl ships no Linux UAPI headers; borrow the host's, as sysvinit does.
mkdir uapi
uapi uapi
CPPFLAGS="-idirafter $PWD/uapi" ./configure --build="$(cc -dumpmachine)" \
    --host=$MACHINE-linux-musl --disable-nls --disable-fuse2fs --disable-debugfs \
    --disable-imager --disable-defrag --disable-uuidd \
    --disable-tdb --without-libarchive --without-libmagic > "$out/configure.log" 2>&1
make -s -j"${JOBS:-6}" libs
make -s -j"${JOBS:-6}" -C e2fsck e2fsck
make -s -j"${JOBS:-6}" -C resize resize2fs
llvm-strip -o "$out/resize2fs" resize/resize2fs
llvm-strip -o "$out/e2fsck" e2fsck/e2fsck
