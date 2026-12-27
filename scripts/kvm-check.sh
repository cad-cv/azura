#!/bin/sh
# Build, test and measure on an arm64 machine with KVM (bare metal, or a VM
# with nested virtualization). Usage: scripts/kvm-check.sh [tests|bench|all].
# Tools come from scripts/install-deps.sh. Results land in build/kvm/.
set -eu
cd "$(dirname "$0")/.."
what=${1:-all}
case $what in tests|bench|all) ;; *) echo "usage: $0 [tests|bench|all]" >&2; exit 2;; esac
[ "$(uname -m)" = aarch64 ] || { echo "KVM needs an aarch64 host, this is $(uname -m)" >&2; exit 1; }
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "no access to /dev/kvm (is this metal, are you in group kvm?)" >&2; exit 1; }
PATH="/usr/lib/llvm-21/bin:$PATH"
out=build/kvm
CPUS=${CPUS:-4}
export PATH CPUS KVM=1
mkdir -p "$out"
{ date -u; uname -r; qemu-system-aarch64 --version | head -1; lscpu; git rev-parse HEAD; } >"$out/host.txt"

make -sj"$(nproc)" build/kernel.elf build/console.cpio
status=0
if [ "$what" != bench ]; then
    make -sj"$(nproc)" check-smp CPUS="$CPUS" >"$out/tests.txt" 2>&1 || status=1
    tail -20 "$out/tests.txt"
else
    make -s check-smp T=smoke
fi
if [ "$what" != tests ]; then
    # check-smp left a QEMU wrapper that adds KVM and the host CPU. The
    # benchmarks set their own core count, which wins.
    export PATH="$PWD/build/smp/bin:$PATH" SMP_KVM=1 SMP_GIC=host SMP_CPUS="$CPUS"
    for suite in bench-disk bench-build bench-linux; do
        make -s "$suite" >"$out/$suite.txt" 2>&1 || { status=1; echo "$suite failed"; }
        tail -40 "$out/$suite.txt"
    done
fi
exit $status
