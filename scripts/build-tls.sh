#!/bin/sh
# Build pinned Mbed TLS static libraries for the musl HTTPS client.
set -eu
root=$PWD
mkdir -p build/tls
cd build/tls
archive=mbedtls-3.6.8.tar.bz2
sha=bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b
if ! test -f "$archive"; then
    curl -fsSL --retry 2 "https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.8/$archive" -o download
    echo "$sha  download" | sha256sum -c -
    mv download "$archive"
fi
echo "$sha  $archive" | sha256sum -c -
tar xf "$archive" --strip-components=1
export MUSL="$root/build/musl/usr"
unset MAKEFLAGS
make -sj"${JOBS:-6}" -C library CC="$root/scripts/musl-cc.sh" AR=llvm-ar static
touch .installed
