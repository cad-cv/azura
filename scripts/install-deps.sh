#!/bin/sh
# Install build and test dependencies using the host's Linux package manager.
# Run scripts/install-deps.sh --dry-run [distro] to preview commands.
set -eu

preview=false
case "${1-}" in
    --dry-run) preview=true; shift ;;
    -h|--help) echo "Usage: $0 [--dry-run [distro]]"; exit ;;
esac
if [ "$#" -eq 0 ]; then
    release=/etc/os-release
    [ -r "$release" ] || release=/usr/lib/os-release
    . "$release"
    distro=$ID
    family=${ID_LIKE-}
elif "$preview" && [ "$#" -eq 1 ]; then
    distro=$1
    family=
else
    echo "Usage: $0 [--dry-run [distro]]" >&2
    exit 2
fi

run() {
    if [ "$(id -u)" != 0 ]; then
        if command -v sudo >/dev/null || "$preview"; then
            set -- sudo "$@"
        elif command -v doas >/dev/null; then
            set -- doas "$@"
        else
            echo "Run as root or install sudo or doas." >&2
            exit 1
        fi
    fi
    if "$preview"; then
        echo "$*"
    else
        "$@"
    fi
}

set -- git make python3 curl bzip2 cpio gzip tar patch perl bc e2fsprogs fakeroot openssl ca-certificates
case " $distro $family " in
    *" ubuntu "*|*" debian "*)
        run apt-get update
        set -- "$@" qemu-system-arm qemu-system-x86 ovmf qemu-utils mtools xz-utils build-essential device-tree-compiler gdb-multiarch
        case " $distro $family " in
            *" ubuntu "*)
                run apt-get install -y "$@" clang-21 lld-21 llvm-21 libclang-rt-21-dev
                echo 'Before building, run: export PATH="/usr/lib/llvm-21/bin:$PATH"'
                ;;
            *)
                run apt-get install -y "$@" clang lld llvm libclang-rt-dev
                ;;
        esac
        ;;
    *" fedora "*)
        run dnf install -y "$@" xz gcc glibc-devel dtc gdb qemu-system-aarch64-core qemu-system-x86-core edk2-ovmf mtools clang lld llvm compiler-rt
        ;;
    *" arch "*)
        # Arch packages Python 3 as python.
        run pacman -S --needed --noconfirm git make python curl bzip2 cpio gzip tar patch perl bc e2fsprogs fakeroot openssl ca-certificates \
            xz base-devel dtc gdb qemu-system-aarch64 qemu-system-x86 edk2-ovmf mtools clang lld llvm compiler-rt
        ;;
    *" alpine "*)
        run apk add "$@" xz build-base linux-headers dtc gdb qemu-system-aarch64 qemu-system-x86_64 ovmf mtools clang lld llvm compiler-rt bash coreutils
        ;;
    *" opensuse "*|*" opensuse-"*|*" suse "*)
        run zypper --non-interactive install "$@" xz gcc glibc-devel dtc gdb qemu-arm qemu-x86 qemu-ovmf-x86_64 mtools clang lld llvm compiler-rt
        ;;
    *)
        echo "Unsupported distribution: $distro. Supported: Ubuntu, Debian, Fedora, Arch, Alpine, openSUSE." >&2
        exit 1
        ;;
esac
