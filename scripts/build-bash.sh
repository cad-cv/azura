#!/bin/sh
# Build static Bash with job control and bundled termcap.
# Run via make bash, optionally setting JOBS.
. ./scripts/userland-common.sh
prepare bash bash-5.2.37.tar.gz \
    9599b22ecd1d5787ad7d3b7bf0c59f312b3396d1e281175dd1f8a4014da621ff \
    bash/bash_5.2.37.orig.tar.xz \
    370704c9c859f4060b7df19055e43bb9b5fa09d887699cf6ba87885c5485d36a

bash_cv_job_control_missing=present bash_cv_getcwd_malloc=yes bash_cv_pgrp_pipe=no \
    ./configure --build="$(cc -dumpmachine)" --host=$MACHINE-linux-musl \
    --enable-static-link --without-bash-malloc --disable-nls --enable-job-control \
    --without-curses --prefix=/ > "$out/configure.log"
# Shells that are not login shells read this for the prompt.
sed -i 's|^/\* #define SYS_BASHRC .*|#define SYS_BASHRC "/etc/bash/azura.sh"|' config-top.h
grep -q '^#define SYS_BASHRC' config-top.h
# Bundled termcap calls write without its POSIX declaration.
sed -i "1i#include <unistd.h>" lib/termcap/tparam.c
# The host tools use old-style definitions, which C23 (GCC 15) rejects.
make -s -j"${JOBS:-6}" CC_FOR_BUILD="cc -std=gnu17" bash > "$out/compile.log" 2>&1 || {
    tail -40 "$out/compile.log" >&2
    exit 1
}
llvm-strip -o "$out/bash" bash
