#!/bin/sh
# Fetch and unpack the pinned lwIP source and license for Make.
set -eu
. scripts/lwip.sources
mkdir -p build/lwip
cd build/lwip
archive=lwip.tar.gz
if ! test -f "$archive"; then
    archive=lwip.tmp
    curl -fsSL --retry 2 "$url" -o "$archive"
fi
echo "$sha256  $archive" | sha256sum -c -
test "$archive" = lwip.tar.gz || mv "$archive" lwip.tar.gz
tar xf lwip.tar.gz --strip-components=1
touch .ready
